#include "hud_app.h"

#include <algorithm>
#include <cmath>
#include <csignal>
#include <ctime>
#include <sys/stat.h>
#include <unistd.h>

#include "util.h"

namespace sfhud {

namespace {

std::string formatRelativeLastPlayed(uint64_t lastPlayedEpoch, uint64_t nowEpoch) {
    if (lastPlayedEpoch == 0ULL || nowEpoch == 0ULL) return "";
    if (lastPlayedEpoch >= nowEpoch || (nowEpoch - lastPlayedEpoch) < 90ULL) return "just now";
    uint64_t diff = nowEpoch - lastPlayedEpoch;
    if (diff < 3600ULL) return strfmt("%llum ago", static_cast<unsigned long long>(diff / 60ULL));
    if (diff < 86400ULL) return strfmt("%lluh ago", static_cast<unsigned long long>(diff / 3600ULL));
    uint64_t days = diff / 86400ULL;
    if (days == 1ULL) return "yesterday";
    if (days < 30ULL) return strfmt("%llud ago", static_cast<unsigned long long>(days));
    if (days < 365ULL) return strfmt("%llumo ago", static_cast<unsigned long long>(days / 30ULL));
    return strfmt("%lluy ago", static_cast<unsigned long long>(days / 365ULL));
}

void drawFavoriteStar(DrawList& dl, float cx, float cy, float outerR, bool filled, Color col) {
    const float innerR = outerR * 0.43f;
    float vx[10], vy[10];
    for (int k = 0; k < 10; ++k) {
        float ang = -1.57079633f + static_cast<float>(k) * 0.62831853f;
        float rad = (k & 1) ? innerR : outerR;
        vx[k] = cx + rad * std::cos(ang);
        vy[k] = cy + rad * std::sin(ang);
    }
    if (filled) {
        dl.circle(cx, cy, outerR * 1.42f, withAlpha(col, 0.16f));
        dl.circle(cx, cy, innerR * 0.92f, col);
        for (int p = 0; p < 5; ++p) {
            dl.line(cx, cy, vx[p * 2], vy[p * 2], outerR * 0.34f, col);
        }
        for (int k = 0; k < 10; ++k) {
            int nk = (k + 1) % 10;
            dl.line(vx[k], vy[k], vx[nk], vy[nk], 1.7f, col);
        }
    } else {
        for (int k = 0; k < 10; ++k) {
            int nk = (k + 1) % 10;
            dl.line(vx[k], vy[k], vx[nk], vy[nk], 1.55f, col);
        }
    }
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// JobRunner

JobRunner::~JobRunner() {
    {
        std::lock_guard<std::mutex> lk(mu_);
        stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void JobRunner::post(std::function<void()> job) {
    if (!async_) {
        job();
        return;
    }
    std::lock_guard<std::mutex> lk(mu_);
    queue_.push_back(std::move(job));
    if (!thread_.joinable()) thread_ = std::thread(&JobRunner::loop, this);
    cv_.notify_all();
}

void JobRunner::loop() {
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [&] { return stop_ || !queue_.empty(); });
            if (queue_.empty()) return;
            job = std::move(queue_.front());
            queue_.pop_front();
            busy_ = true;
        }
        job();
        {
            std::lock_guard<std::mutex> lk(mu_);
            busy_ = false;
        }
        cv_.notify_all();
    }
}

void JobRunner::waitIdle() {
    if (!async_) return;
    std::unique_lock<std::mutex> lk(mu_);
    cv_.wait(lk, [&] { return queue_.empty() && !busy_; });
}

// ---------------------------------------------------------------------------------------------
// HudApp state & actions

namespace {

// Type scale (~1.5x the first desktop-style draft, tuned for Steam Deck-like legibility in the headset).
constexpr float kTitle = 30, kName = 28, kValue = 26, kBody = 20, kSmall = 16, kCaps = 14;

std::string fmtNum(double v, const char* fmt) {
    if (!std::isfinite(v)) return "\xE2\x80\x94";
    return strfmt(fmt, v);
}

template <typename T, size_t N>
int indexOf(const T (&arr)[N], const T& v) {
    for (size_t i = 0; i < N; ++i)
        if (arr[i] == v) return static_cast<int>(i);
    return -1;
}

const std::vector<std::string> kModeOptsOpenVr{"SGSR 1", "Crisp", "bRCAS", "SGSR 2"};
const std::vector<std::string> kModeOptsOpenXr{"SGSR 1", "Crisp", "bRCAS"};
const std::vector<std::string> kHzOpts{"72", "80", "90", "120", "144 Hz"};

int beatSaberMsaaFromLive(const LiveConfig& live) {
    int m = live.getExtraInt("msaa", 1);
    return (m == 2 || m == 4 || m == 8) ? m : 1;
}

std::string bsPendingExitRestorePath(const HudPaths& paths) {
    return joinPath(paths.sharedHost(), "bs_exit_restore_620980.ini");
}

bool applyTitleBoostPreset(const HudPaths& paths, uint32_t appid, const std::string& installDir,
                           GameBoostPreset preset, std::string* err) {
    if (appid == kBeatSaberAppId) {
        return applyBeatSaberBoostPreset(paths.steamRoot, installDir, preset, err);
    }
    return applyGameBoostPreset(installDir, preset, err);
}

std::string baseMode(const std::string& mode) {
    if (mode == "sgsr1_split") return "sgsr1";
    if (mode == "crisp_split") return "crisp";
    if (mode == "sgsr2_split") return "sgsr2";
    if (mode == "fgpu_split") return "fgpu";
    return mode;
}

// Effective algorithm identity even when 1-Pass Fuse stores mode="passthru" under the hood.
std::string effectiveAlgoForLive(const LiveConfig& live, bool isOpenVr) {
    std::string b = baseMode(live.mode);
    if (b == "passthru") {
        return live.getExtraStr("compalgo") == "crisp" ? "crisp" : "sgsr1";
    }
    if (b == "sgsr2" && !isOpenVr) return "sgsr1";
    return b;
}

}  // namespace

HudApp::HudApp(HudPaths paths, SteamVrBridge* vr, LaunchOptionsClient* launchOptions, bool asyncJobs,
               ServiceControlClient* svc, ReleaseUpdateClient* updater, std::string versionOverride)
    : paths_(std::move(paths)), vr_(vr), lo_(launchOptions), svc_(svc), updater_(updater),
      db_(paths_.profilesJson()), jobs_(asyncJobs) {
    if (!versionOverride.empty()) {
        appVersion = std::move(versionOverride);
    } else if (const char* envV = std::getenv("SF_VR_RELEASE_VERSION_OVERRIDE"); envV && envV[0]) {
        appVersion = envV;
    }
    if (const char* envR = std::getenv("SF_VR_GITHUB_REPO"); envR && envR[0]) {
        githubRepo_ = envR;
    }
    db_.load();
    perfOverlay_ = db_.perfOverlay(false);
    if (db_.hasAutoStart()) {
        autoStart_ = db_.autoStart(true);
    } else if (svc_) {
        autoStart_ = svc_->queryServiceEnabled(true);
    } else {
        autoStart_ = true;
    }
    autoUpdate_ = db_.autoUpdate(false);
    // Explicit startup invariant: bug report collection MUST ALWAYS start OFF, even if
    // toolkit_profiles.json had bug_report_active=true from a tampered or interrupted state.
    bugReportActive_ = false;
    if (db_.bugReportActive(false)) {
        db_.setBugReportActive(false);
        db_.save(nullptr);
    }
    startupBugReportVerifiedOff_ = !bugReportActive_ && !db_.bugReportActive(false);
    if (const char* envSkip = std::getenv("SF_VR_HUD_SKIP_SYS_CMDS"); envSkip && std::string(envSkip) == "1") {
        bugReportSkipSysCmds_ = true;
    }
    // Self-healing crash recovery: if a previous sf_vr_hud, SteamVR, or SteamOS session crashed
    // while `bugreport_active/session.json` was open, keep collection OFF and package a recovered
    // privacy-scrubbed .zip into Downloads automatically!
    BugReportSessionMeta interrupted{};
    if (readBugReportSession(paths_, interrupted)) {
        const std::string curBoot = readCurrentBootId();
        std::string ownerComm;
        if (interrupted.ownerPid > 0) {
            readFile(strfmt("/proc/%d/comm", static_cast<int>(interrupted.ownerPid)), ownerComm, 64);
        }
        const bool sameBootLiveOwner = (!interrupted.bootId.empty() && interrupted.bootId == curBoot &&
                                        interrupted.ownerPid > 0 &&
                                        interrupted.ownerPid != static_cast<int32_t>(::getpid()) &&
                                        ::kill(interrupted.ownerPid, 0) == 0 &&
                                        trim(ownerComm) == "sf_vr_hud");
        if (!sameBootLiveOwner) {
            bugReportBusy_ = true;
            BugReportBuildOptions recOpts{};
            recOpts.paths = paths_;
            recOpts.reason = "crash_recovered";
            recOpts.appVersion = appVersion;
            recOpts.selectedAppId = interrupted.selectedAppId;
            recOpts.activeAppId = interrupted.initialActiveAppId;
            recOpts.startedEpoch = interrupted.startedEpoch;
            recOpts.origBootId = interrupted.bootId;
            recOpts.skipSystemCommands = bugReportSkipSysCmds_;
            post([this, recOpts] {
                BugReportResult res = finalizeBugReportZip(recOpts);
                postResult([this, res] {
                    bugReportBusy_ = false;
                    if (res.ok) {
                        lastBugReportZip_ = res.zipPath;
                        lastBugReportBytes_ = res.zipBytes;
                        lastBugReportRecovered_ = true;
                        bugReportError_.clear();
                        setStatus(StatusLine::Ok, "Recovered interrupted bug report \xE2\x86\x92 Downloads/" +
                                                      baseName(res.zipPath));
                    } else {
                        // Preserve bugreport_active/ on transient write failure (e.g. disk full) so recovery can retry!
                        bugReportError_ = res.error;
                    }
                });
            });
        }
    }
    live_ = readLiveConfig(paths_, 0, nullptr);
    if (updater_ && isGithubReleaseInstall()) {
        checkForUpdates(/*startupAuto=*/true);
    }
}

HudApp::~HudApp() {
    flushLive();
    finalizeBugReportSyncOnExit();
    if (leasePublishedActive_) {
        revokeCompositorLease(paths_);
        leasePublishedActive_ = false;
    }
    jobs_.waitIdle();
}

void HudApp::post(std::function<void()> work) { jobs_.post(std::move(work)); }

void HudApp::postResult(std::function<void()> apply) {
    std::lock_guard<std::mutex> lk(resultsMu_);
    results_.push_back(std::move(apply));
}

void HudApp::drainResults() {
    for (int pass = 0; pass < 4; ++pass) {
        std::vector<std::function<void()>> pending;
        {
            std::lock_guard<std::mutex> lk(resultsMu_);
            if (results_.empty()) break;
            pending.swap(results_);
        }
        for (auto& fn : pending) fn();
    }
}

void HudApp::setStatus(StatusLine::Kind k, const std::string& text) {
    status_.kind = k;
    status_.text = text;
    status_.atMs = nowMs_;
}

GameInfo* HudApp::findGame(uint32_t appid) {
    for (GameInfo& g : games_)
        if (g.appid == appid) return &g;
    return nullptr;
}

const GameInfo* HudApp::selectedGame() const {
    for (const GameInfo& g : games_)
        if (g.appid == selected_) return &g;
    return nullptr;
}

bool HudApp::isSelectedUpscalerOff() const {
    const GameInfo* g = selectedGame();
    return g != nullptr && !g->enabled;
}

bool HudApp::requireUpscalerEnabled() {
    if (!isSelectedUpscalerOff()) return true;
    setStatus(StatusLine::Info, "Turn 'Enable upscale' ON first to adjust settings");
    return false;
}

void HudApp::refreshGames() {
    if (discovering_ || enableBusy_) return;
    discovering_ = true;
    HudPaths paths = paths_;
    LaunchOptionsClient* lo = lo_;
    uint32_t curActive = (vr_ && vr_->connected()) ? vr_->activeSceneAppId() : activeAppId_;
    observeBeatSaberSceneTransition(curActive);
    post([this, paths, lo, curActive] {
        struct MigratedLo {
            uint32_t appid = 0;
            std::string prevOpts;
            std::string newOpts;
        };
        ProfilesDb freshDb(paths.profilesJson());
        freshDb.load();
        std::vector<GameInfo> found = discoverGames(paths, freshDb);
        std::vector<std::pair<uint32_t, bool>> hybridUpdates;
        std::vector<MigratedLo> migratedUpdates;
        std::string cefErr;
        bool cefBatchOk = false;
        if (lo && !found.empty()) {
            std::vector<uint32_t> ids;
            std::vector<uint32_t> typeQueryIds;
            for (const GameInfo& g : found) {
                if (g.supported()) ids.push_back(g.appid);
                if (g.runtime != GameRuntime::LeptonAndroid) typeQueryIds.push_back(g.appid);
            }
            std::map<uint32_t, std::string> opts;
            if (lo->getBatch(ids, opts, cefErr)) {
                cefBatchOk = true;
                for (GameInfo& g : found) {
                    auto it = opts.find(g.appid);
                    if (it == opts.end()) continue;
                    g.launchOptions = it->second;
                    g.launchOptionsKnown = true;
                    g.enabled = launchOptionsEnabled(it->second);
                    if (it->second.find("SF_VR_ENABLE_FLAT_VRS=1") != std::string::npos) {
                        g.runtime = GameRuntime::FlatTheater;
                    }
                }
            }
            if (!typeQueryIds.empty()) {
                std::map<uint32_t, int> launchTypes;
                std::string typeErr;
                if (lo->getPrimaryVrLaunchTypes(typeQueryIds, launchTypes, typeErr)) {
                    for (GameInfo& g : found) {
                        auto tit = launchTypes.find(g.appid);
                        if (tit == launchTypes.end()) continue;
                        int vrType = tit->second & 0xff;
                        bool hasFlatOpt = (tit->second & kLaunchFlagHasFlat) != 0;
                        // Steam eType: 16 = OpenXR, 5 = OpenVR, 0 = flat-only launch options (no VR launch option)
                        if (vrType == 0 &&
                            g.launchOptions.find("SF_VR_ENABLE_OPENXR=1") == std::string::npos &&
                            g.launchOptions.find("SF_VR_ENABLE_OPENVR=1") == std::string::npos) {
                            g.runtime = GameRuntime::FlatTheater;
                            g.nativeVrRuntime = GameRuntime::FlatTheater;
                            g.supportsHybridFlat = false;
                            g.cpuAffinity = freshDb.cpuAffinity(g.appid, false);
                        } else {
                            if (g.dualXrAndOvr) {
                                if (vrType == 16) g.nativeVrRuntime = GameRuntime::HostProton;
                                else if (vrType == 5) g.nativeVrRuntime = GameRuntime::OpenVrLegacy;
                            }
                            if (g.nativeVrRuntime != GameRuntime::FlatTheater &&
                                g.nativeVrRuntime != GameRuntime::LeptonAndroid) {
                                g.supportsHybridFlat = hasFlatOpt;
                                if (freshDb.supportsHybrid(g.appid) != hasFlatOpt) {
                                    hybridUpdates.emplace_back(g.appid, hasFlatOpt);
                                }
                                bool activeFlat = g.launchOptions.find("SF_VR_ENABLE_FLAT_VRS=1") != std::string::npos;
                                bool activeVr = g.launchOptions.find("SF_VR_ENABLE_OPENXR=1") != std::string::npos ||
                                                g.launchOptions.find("SF_VR_ENABLE_OPENVR=1") != std::string::npos;
                                if (activeFlat) {
                                    g.runtime = GameRuntime::FlatTheater;
                                } else if (activeVr || !hasFlatOpt) {
                                    g.runtime = g.nativeVrRuntime;
                                } else if (freshDb.preferredTargetMode(g.appid) == "flat") {
                                    g.runtime = GameRuntime::FlatTheater;
                                    g.cpuAffinity = freshDb.cpuAffinity(g.appid, false);
                                } else {
                                    g.runtime = g.nativeVrRuntime;
                                }
                            }
                        }
                    }
                }
            }
            // Automatically migrate CEF-confirmed already-enabled HostProton / OpenVrLegacy profiles that
            // predate `STEAM_LAUNCH_WRAPPER_RPO=0` / `STEAM_LAUNCH_WRAPPER_FDM=0` / `SF_VR_ENGINE_PROFILE=`
            // so launching directly from Steam Library never loads Valve's `VK_LAYER_VALVE_rpo` crash or
            // static `VK_LAYER_VALVE_fdm_injection` on Host titles.
            if (cefBatchOk) {
                for (GameInfo& g : found) {
                    if (!g.launchOptionsKnown || !g.enabled) continue;
                    if (g.appid == kBeatSaberAppId && !usesFlatTheaterBroker(g.runtime) &&
                        !freshDb.hasGameBoost(kBeatSaberAppId) &&
                        g.boostPreset == GameBoostPreset::Off &&
                        g.launchOptions.find("--customSettings") != std::string::npos) {
                        GameBoostPreset onDisk = detectBeatSaberBoostPresetOnDisk(paths.steamRoot, g.installDir);
                        g.boostPreset = (onDisk != GameBoostPreset::Off) ? onDisk : GameBoostPreset::Perf;
                        g.gameBoost = true;
                    }
                    const bool isHostOxr = (g.runtime == GameRuntime::HostProton &&
                                            g.launchOptions.find("SF_VR_ENABLE_OPENXR=1") != std::string::npos);
                    const bool isHostOvr = (g.runtime == GameRuntime::OpenVrLegacy &&
                                            g.launchOptions.find("SF_VR_ENABLE_OPENVR=1") != std::string::npos);
                    const bool isFlatVrs = (g.runtime == GameRuntime::FlatTheater &&
                                            g.launchOptions.find("SF_VR_ENABLE_FLAT_VRS=1") != std::string::npos);
                    if (!isHostOxr && !isHostOvr && !isFlatVrs) continue;

                    const bool needRpo = isHostOxr && g.launchOptions.find("STEAM_LAUNCH_WRAPPER_RPO=") == std::string::npos;
                    const bool needFdm = (g.launchOptions.find("DISABLE_VULKAN_FDM_INJECTION_LAYER=1") != std::string::npos || isFlatVrs) &&
                                         g.launchOptions.find("STEAM_LAUNCH_WRAPPER_FDM=") == std::string::npos;
                    const bool needEng = (isHostOxr || isFlatVrs) && g.engineProfile != SF_ENGINE_GENERIC &&
                                         g.launchOptions.find("SF_VR_ENGINE_PROFILE=") == std::string::npos;
                    const bool needFex = isHostOxr && g.cpuAffinity &&
                                         (g.engineProfile == SF_ENGINE_UNITY || g.engineProfile == SF_ENGINE_SOURCE_DXVK9) &&
                                         g.launchOptions.find("FEX_PROFILESTATS=") == std::string::npos;
                    const bool needBsCustom = (g.appid == kBeatSaberAppId) && g.gameBoost && (isHostOxr || isHostOvr) &&
                                              g.launchOptions.find("--customSettings") == std::string::npos;
                    const bool needDropBsCustom = (g.appid == kBeatSaberAppId) && !g.gameBoost &&
                                                  freshDb.hasGameBoost(kBeatSaberAppId) &&
                                                  g.launchOptions.find("--customSettings") != std::string::npos;
                    if (!needRpo && !needFdm && !needEng && !needFex && !needBsCustom && !needDropBsCustom) continue;

                    std::string freshCur, migErr;
                    if (!lo->get(g.appid, freshCur, migErr) || freshCur != g.launchOptions) continue;
                    std::string migrated = freshCur;
                    const std::string anchor = "DISABLE_VULKAN_FDM_INJECTION_LAYER=1";
                    if (needRpo) {
                        size_t pos = migrated.find(anchor);
                        if (pos != std::string::npos) {
                            migrated.insert(pos + anchor.size(), " STEAM_LAUNCH_WRAPPER_RPO=0");
                        } else {
                            const std::string oxrTok = "SF_VR_ENABLE_OPENXR=1";
                            pos = migrated.find(oxrTok);
                            if (pos != std::string::npos) {
                                migrated.insert(pos + oxrTok.size(), " STEAM_LAUNCH_WRAPPER_RPO=0");
                            }
                        }
                    }
                    if (needFdm) {
                        size_t pos = migrated.find(anchor);
                        if (pos != std::string::npos) {
                            migrated.insert(pos + anchor.size(), " STEAM_LAUNCH_WRAPPER_FDM=0");
                        } else {
                            const std::string flatVrsTok = "SF_VR_ENABLE_FLAT_VRS=1";
                            pos = migrated.find(flatVrsTok);
                            if (pos != std::string::npos) {
                                migrated.insert(pos + flatVrsTok.size(),
                                                " DISABLE_VULKAN_FDM_INJECTION_LAYER=1 STEAM_LAUNCH_WRAPPER_FDM=0");
                            }
                        }
                    }
                    if (needEng) {
                        const std::string engTok = strfmt(" SF_VR_ENGINE_PROFILE=%s", sfEngineProfileLabel(g.engineProfile));
                        const std::string flatAppTok = strfmt("SF_VR_FLAT_APPID=%u", g.appid);
                        const std::string flatVrsTok = "SF_VR_ENABLE_FLAT_VRS=1";
                        const std::string vrsTok = "SF_VR_ENABLE_SCENE_VRS=1";
                        size_t pos = migrated.find(flatAppTok);
                        if (pos != std::string::npos) {
                            migrated.insert(pos + flatAppTok.size(), engTok);
                        } else if ((pos = migrated.find(flatVrsTok)) != std::string::npos) {
                            migrated.insert(pos + flatVrsTok.size(), engTok);
                        } else if ((pos = migrated.find(vrsTok)) != std::string::npos) {
                            migrated.insert(pos + vrsTok.size(), engTok);
                        } else {
                            const std::string oxrTok = "SF_VR_ENABLE_OPENXR=1";
                            pos = migrated.find(oxrTok);
                            if (pos != std::string::npos) {
                                migrated.insert(pos + oxrTok.size(), engTok);
                            }
                        }
                    }
                    if (needFex) {
                        size_t pos = migrated.find("taskset -c 2-7 ");
                        if (pos != std::string::npos) {
                            migrated.insert(pos, "FEX_PROFILESTATS=0 ");
                        } else {
                            pos = migrated.find("%command%");
                            if (pos != std::string::npos) migrated.insert(pos, "FEX_PROFILESTATS=0 ");
                        }
                    }
                    if (needBsCustom && migrated.find("%command%") != std::string::npos) {
                        migrated += " --customSettings";
                    }
                    if (needDropBsCustom) {
                        size_t pos = migrated.find(" --customSettings");
                        if (pos != std::string::npos) migrated.erase(pos, 17);
                    }
                    std::string verified;
                    if (migrated != freshCur && lo->set(g.appid, migrated, verified, migErr) &&
                        (verified == migrated || verified.empty())) {
                        migratedUpdates.push_back(MigratedLo{g.appid, freshCur, migrated});
                        g.launchOptions = migrated;
                    }
                }
            }
            std::map<uint32_t, uint64_t> cefLastPlayed;
            std::string lpErr;
            if (lo->getLastPlayedBatch(ids, cefLastPlayed, lpErr)) {
                for (GameInfo& g : found) {
                    auto lpit = cefLastPlayed.find(g.appid);
                    if (lpit != cefLastPlayed.end() && lpit->second > g.lastPlayed) {
                        g.lastPlayed = lpit->second;
                    }
                }
            }
            sortLibraryGames(found);
            if (curActive != kBeatSaberAppId) {
                std::string pendPath = bsPendingExitRestorePath(paths);
                std::string pendText;
                const bool havePend = isFile(pendPath) && readFile(pendPath, pendText) && !pendText.empty();
                for (const GameInfo& g : found) {
                    if (g.appid != kBeatSaberAppId || usesFlatTheaterBroker(g.runtime)) continue;
                    if (g.enabled && g.gameBoost) {
                        if (havePend) unlink(pendPath.c_str());
                        applyBeatSaberBoostPreset(paths.steamRoot, g.installDir, g.boostPreset, nullptr);
                    } else if (havePend) {
                        restoreBeatSaberFromBackupText(paths.steamRoot, g.installDir, pendText);
                        unlink(pendPath.c_str());
                    } else if (g.launchOptionsKnown && !g.enabled) {
                        applyBeatSaberBoostPreset(paths.steamRoot, g.installDir, GameBoostPreset::Off, nullptr);
                    }
                }
            }
        }
        const bool hadLoClient = (lo != nullptr);
        postResult([this, found, cefErr, hadLoClient, hybridUpdates, migratedUpdates] {
            if (enableBusy_) {
                discovering_ = false;
                return;
            }
            db_.load();
            bool dbMutated = false;
            for (const GameInfo& g : found) {
                if (g.appid == kBeatSaberAppId && g.gameBoost && !db_.hasGameBoost(kBeatSaberAppId)) {
                    db_.setGameBoostPreset(kBeatSaberAppId, g.boostPreset);
                    dbMutated = true;
                }
            }
            for (const auto& hu : hybridUpdates) {
                if (db_.supportsHybrid(hu.first) != hu.second) {
                    db_.setSupportsHybrid(hu.first, hu.second);
                    dbMutated = true;
                }
            }
            for (const MigratedLo& m : migratedUpdates) {
                db_.recordEnabled(m.appid, m.prevOpts, m.newOpts);
                dbMutated = true;
            }
            if (dbMutated) db_.save(nullptr);
            games_ = found;
            discovering_ = false;
            discoveredOnce_ = !hadLoClient || found.empty() || cefErr.empty();
            if (!cefErr.empty()) setStatus(StatusLine::Info, "Steam CEF: " + cefErr + " \xE2\x80\x94 showing last known state");
            if (activeAppId_ && activeAppId_ != lastAutoSelected_ && findGame(activeAppId_)) {
                lastAutoSelected_ = activeAppId_;
                selectApp(activeAppId_);
            } else if (selected_ && !findGame(selected_)) {
                selectApp(0);
            } else {
                selectApp(selected_);
            }
        });
    });
}

void HudApp::selectApp(uint32_t appid) {
    if (liveDirty_) writeLiveNow();
    if (selected_ != appid) {
        rightScrollTarget_ = 0.0;
        rightScroll_ = 0.0;
    }
    selected_ = appid;
    live_ = readLiveConfig(paths_, appid, &liveFromAppFile_);
    flatLive_ = readFlatLiveConfig(paths_, appid);
    flatTelem_ = readFlatLayerTelemetry(paths_, appid);
    targetPx_ = 3024;
    hz_ = 90;
    hasResOverride_ = false;
    const GameInfo* g = selectedGame();
    if (g) {
        targetPx_ = g->targetPx;
        hz_ = g->hz;
        hasResOverride_ = g->hasResOverride;
    }
    if (appid && (!g || usesVrVideoOverrides(g->runtime)) && vr_ && vr_->connected()) {
        int v = 0;
        if (vr_->getAppInt(appid, "resolutionOverride", v) && v > 0) {
            targetPx_ = v;
            hasResOverride_ = true;
        }
        if (vr_->getAppInt(appid, "preferredRefreshRate", v) && v > 0) hz_ = v;
    }
}

void HudApp::setFlatConfig(const SfFlatConfig& c) {
    const GameInfo* g = selectedGame();
    if (!g || !usesFlatTheaterBroker(g->runtime)) return;
    if (!requireUpscalerEnabled()) return;
    SfFlatConfig clamped = c;
    sfClampFlatConfig(clamped);
    flatLive_ = clamped;
    std::string err;
    if (!writeFlatLiveConfig(paths_, g->appid, clamped, &err)) {
        setStatus(StatusLine::Error, "Flat config write failed: " + err);
        return;
    }
    setStatus(StatusLine::Ok, strfmt("Theater VRS \xE2\x86\x92 flat/%u/live.ini (hot-reload \xE2\x89\xA4 200 ms)", g->appid));
}

void HudApp::setFlatResolution(const std::string& res) {
    GameInfo* g = findGame(selected_);
    if (!g || !usesFlatTheaterBroker(g->runtime) || enableBusy_) return;
    if (!requireUpscalerEnabled()) return;
    uint32_t appid = g->appid;
    std::string prevRes = g->flatRes;
    g->flatRes = res;
    LaunchOptionsClient* lo = lo_;
    HudPaths paths = paths_;
    post([this, paths, appid, res, prevRes, lo] {
        ProfilesDb db(paths.profilesJson());
        db.load();
        std::string curRes = "Default", err, ver;
        bool haveBackup = db.hasOrigFlatRes(appid);
        if (!haveBackup && lo && lo->getResolutionOverride(appid, curRes, err)) {
            db.recordOrigFlatRes(appid, curRes);
            db.save(nullptr);
            haveBackup = true;
        }
        bool ok = false;
        if (!lo) {
            err = "Steam CEF client unavailable";
        } else if (!haveBackup) {
            err = err.empty() ? std::string("Failed to snapshot original ResolutionOverride") : err;
        } else if (lo->setResolutionOverride(appid, res, ver, err) && (ver == res || ver.empty())) {
            ok = true;
            db.setFlatRes(appid, res);
            db.save(nullptr);
        }
        postResult([this, appid, res, prevRes, ok, err] {
            db_.load();
            if (GameInfo* gi = findGame(appid)) gi->flatRes = ok ? res : prevRes;
            if (ok) {
                setStatus(StatusLine::Ok,
                          "Window res set to " +
                              (res == "Default" ? std::string("720p Perf (pair with SGSR 1 / Crisp Upscaler)") : res) +
                              " \xC2\xB7 restart game to apply");
            } else {
                setStatus(StatusLine::Error, "SetAppResolutionOverride failed: " + err);
            }
        });
    });
}

void HudApp::applyFlatPreset(int index) {
    GameInfo* g = findGame(selected_);
    if (!g || !usesFlatTheaterBroker(g->runtime) || enableBusy_) return;
    if (!requireUpscalerEnabled()) return;
    std::vector<const FlatPreset*> presets = curatedFlatPresetsForApp(selected_);
    if (index < 0 || static_cast<size_t>(index) >= presets.size()) return;
    const FlatPreset& p = *presets[static_cast<size_t>(index)];

    SfFlatConfig nextCfg = flatPresetLiveConfig(p, flatLive_);
    flatLive_ = nextCfg;
    std::string liveErr;
    if (!writeFlatLiveConfig(paths_, g->appid, nextCfg, &liveErr)) {
        setStatus(StatusLine::Error, "Flat config write failed: " + liveErr);
        return;
    }

    uint32_t appid = g->appid;
    std::string wantRes = (p.flatRes && p.flatRes[0]) ? std::string(p.flatRes) : std::string("1920x1080");
    std::string prevRes = g->flatRes;
    bool needResUpdate = (prevRes != wantRes);
    bool prevAff = g->cpuAffinity;
    bool wantAff = (p.affinity >= 0) ? (p.affinity != 0) : prevAff;
    bool needAffUpdate = (p.affinity >= 0 && prevAff != wantAff);
    std::string presetTitle = p.title;

    if (!needResUpdate && !needAffUpdate) {
        setStatus(StatusLine::Ok,
                  std::string("Preset \xE2\x80\x9C") + presetTitle + "\xE2\x80\x9D applied (hot-reload \xE2\x89\xA4 200 ms)");
        return;
    }

    g->flatRes = wantRes;
    if (needAffUpdate) g->cpuAffinity = wantAff;
    SfEngineProfile engProf = g->engineProfile;
    LaunchOptionsClient* lo = lo_;
    HudPaths paths = paths_;
    post([this, paths, appid, engProf, wantRes, prevRes, needResUpdate, wantAff, prevAff, needAffUpdate, presetTitle, lo] {
        ProfilesDb db(paths.profilesJson());
        db.load();
        std::string err;
        bool resOk = !needResUpdate;
        if (needResUpdate) {
            std::string curRes = "Default", ver;
            bool haveBackup = db.hasOrigFlatRes(appid);
            if (!haveBackup && lo && lo->getResolutionOverride(appid, curRes, err)) {
                db.recordOrigFlatRes(appid, curRes);
                db.save(nullptr);
                haveBackup = true;
            }
            if (!lo) {
                err = "Steam CEF client unavailable";
            } else if (!haveBackup) {
                if (err.empty()) err = "Failed to snapshot original ResolutionOverride";
            } else if (lo->setResolutionOverride(appid, wantRes, ver, err) && (ver == wantRes || ver.empty())) {
                resOk = true;
                db.setFlatRes(appid, wantRes);
                db.save(nullptr);
            }
        }
        bool affOk = !needAffUpdate;
        std::string verOpts;
        if (needAffUpdate) {
            db.setCpuAffinity(appid, wantAff);
            std::string cur, loErr;
            std::string newOpts = buildLaunchOptions(paths, appid, GameRuntime::FlatTheater, wantAff, false, false, engProf);
            if (lo && lo->get(appid, cur, loErr) && lo->set(appid, newOpts, verOpts, loErr)) {
                affOk = true;
                db.recordEnabled(appid, cur, newOpts);
            } else if (err.empty()) {
                err = loErr.empty() ? std::string("LaunchOptions update failed") : loErr;
            }
            db.save(nullptr);
        }
        postResult([this, appid, wantRes, prevRes, needResUpdate, resOk, wantAff, prevAff, needAffUpdate, affOk, verOpts, presetTitle, err] {
            db_.load();
            if (GameInfo* gi = findGame(appid)) {
                if (needResUpdate) gi->flatRes = resOk ? wantRes : prevRes;
                if (needAffUpdate) {
                    gi->cpuAffinity = affOk ? wantAff : prevAff;
                    if (affOk) {
                        gi->launchOptions = verOpts;
                        gi->launchOptionsKnown = true;
                    }
                }
            }
            if (resOk && affOk) {
                std::string resLbl = (wantRes == "Default") ? "720p Perf" : wantRes;
                std::string note = needResUpdate ? (" \xC2\xB7 Window res " + resLbl + " on next launch") : "";
                setStatus(StatusLine::Ok, std::string("Preset \xE2\x80\x9C") + presetTitle + "\xE2\x80\x9D applied" + note);
            } else {
                setStatus(StatusLine::Error, std::string("Preset \xE2\x80\x9C") + presetTitle + "\xE2\x80\x9D failed: " + err);
            }
        });
    });
}

static std::string buildAppLaunchOpts(const HudPaths& paths, uint32_t appid, GameRuntime runtime,
                                      SfEngineProfile engineProfile, bool cpuAffinity, bool gameBoost,
                                      bool fdm, const LiveConfig& live);

void HudApp::setHybridFlatMode(bool wantFlat) {
    GameInfo* g = findGame(selected_);
    if (!g || !g->supportsHybridFlat || enableBusy_ || launchBusy_) return;
    GameRuntime newRt = wantFlat ? GameRuntime::FlatTheater : g->nativeVrRuntime;
    if (g->runtime == newRt) return;

    uint32_t appid = g->appid;
    bool wasEnabled = g->enabled;
    rightScrollTarget_ = 0.0;
    rightScroll_ = 0.0;
    launchLockAppId_ = 0;
    launchLockUntilMs_ = -1e9;
    launchMinimizePending_ = false;
    g->runtime = newRt;
    if (!db_.hasCpuAffinity(appid)) {
        g->cpuAffinity = !wantFlat;
    }
    db_.setPreferredTargetMode(appid, wantFlat ? "flat" : "vr");
    db_.save(nullptr);

    if (wantFlat) {
        flatLive_ = readFlatLiveConfig(paths_, appid);
    } else {
        live_ = readLiveConfig(paths_, appid, &liveFromAppFile_);
        readDiskSteamVrVideo(paths_, appid, targetPx_, hz_, &hasResOverride_);
    }

    if (!wasEnabled) {
        setStatus(StatusLine::Info,
                  wantFlat ? "Switched target mode to Flat Theater \xC2\xB7 Toggle ON to enable eye-tracked VRS"
                           : "Switched target mode to 3D VR \xC2\xB7 Toggle ON to enable VR Super-Resolution");
        return;
    }

    // Game is currently ON: cleanly tear down old mode's overrides and apply the new mode's LaunchOptions + video!
    if (!wantFlat) {
        flatSessions_.revokeApp(paths_, appid);
        SfFlatConfig offCfg = flatLive_;
        offCfg.enabled = false;
        offCfg.mode = SF_FLAT_MODE_OFF;
        writeFlatLiveConfig(paths_, appid, offCfg, nullptr);
    }
    enableBusy_ = true;
    HudPaths paths = paths_;
    LiveConfig live = live_;
    SfFlatConfig flatCfg = flatLive_;
    GameRuntime vrRt = g->nativeVrRuntime;
    SfEngineProfile engProf = g->engineProfile;
    bool cpuAff = g->cpuAffinity;
    bool fdm = g->fdm;
    bool gameBoost = g->supportsBoostCfg && g->gameBoost;
    int targetPx = targetPx_ > 0 ? targetPx_ : 3024;
    int hz = hz_;
    LaunchOptionsClient* lo = lo_;
    SteamVrBridge* vr = vr_;

    post([this, paths, appid, wantFlat, vrRt, engProf, cpuAff, fdm, gameBoost, targetPx, hz, live, flatCfg, lo, vr]() mutable {
        ProfilesDb db(paths.profilesJson());
        db.load();
        db.setPreferredTargetMode(appid, wantFlat ? "flat" : "vr");
        std::string err, verified;
        bool ok = false;

        StageResult st = ensureLayersStaged(paths);
        if (!st.error.empty()) {
            err = "layer staging: " + st.error;
        } else if (!lo) {
            err = "Steam CEF client unavailable";
        } else {
            // Recompose cleanly from original stock LaunchOptions so VR & Flat env vars never stack!
            std::string curLo, gErr;
            lo->get(appid, curLo, gErr);
            std::string baseOrig = db.hasOrig(appid) ? db.origLaunchOptions(appid) : stripSrlLaunchOptions(curLo);
            if (hasAnySrlLaunchMarker(baseOrig)) baseOrig = stripSrlLaunchOptions(baseOrig);

            if (wantFlat) {
                if (db.hasStockVideo(appid)) restoreStockVideoIfRecorded(db, appid);
                flatCfg.enabled = true;
                if (flatCfg.mode == SF_FLAT_MODE_OFF) {
                    flatCfg.mode = flatCfg.eyetrack ? SF_FLAT_MODE_THEATER_VRS : SF_FLAT_MODE_FIXED;
                }
                std::string srlOpts = buildLaunchOptions(paths, appid, GameRuntime::FlatTheater, cpuAff, false, false, engProf);
                std::string fullOpts = baseOrig.empty() ? srlOpts : (srlOpts + " " + baseOrig);
                // Preserve user args around %command% cleanly via recordEnabled after setting baseOrig -> srlOpts
                if (writeFlatLiveConfig(paths, appid, flatCfg, &err) && lo->set(appid, srlOpts, verified, err)) {
                    ok = true;
                    db.recordEnabled(appid, baseOrig, srlOpts);
                    std::string curFlatRes = "Default", resErr, verRes;
                    bool haveBackup = db.hasOrigFlatRes(appid);
                    if (!haveBackup && lo->getResolutionOverride(appid, curFlatRes, resErr)) {
                        db.recordOrigFlatRes(appid, curFlatRes);
                        haveBackup = true;
                    }
                    if (haveBackup) {
                        std::string wantRes = db.flatRes(appid, "1920x1080");
                        if (lo->setResolutionOverride(appid, wantRes, verRes, resErr) &&
                            (verRes == wantRes || verRes.empty())) {
                            db.setFlatRes(appid, wantRes);
                        }
                    }
                }
                (void)fullOpts;
            } else {
                if (db.hasOrigFlatRes(appid)) {
                    std::string origFlatRes = db.origFlatRes(appid);
                    std::string verRes, resErr;
                    bool cefOk = lo->setResolutionOverride(appid, origFlatRes, verRes, resErr) &&
                                 (verRes == origFlatRes || verRes.empty());
                    bool diskOk = restoreDiskLocalConfigFlatRes(paths, appid, origFlatRes);
                    if (cefOk || diskOk) {
                        db.clearOrigFlatRes(appid);
                    }
                }
                captureStockVideoIfNeeded(db, appid);
                if (live.renderPx <= 0) live.renderPx = 1728;
                if (targetPx > 0) {
                    double raw = std::round((static_cast<double>(live.renderPx) / static_cast<double>(targetPx)) * 10000.0) / 10000.0;
                    live.scale = std::min(1.0, std::max(0.35, raw));
                }
                std::string vrOpts = buildAppLaunchOpts(paths, appid, vrRt, engProf, cpuAff, gameBoost, fdm, live);
                if (writeLiveConfigs(paths, appid, live, nullptr) && lo->set(appid, vrOpts, verified, err)) {
                    ok = true;
                    db.recordEnabled(appid, baseOrig, vrOpts);
                    if (vr && vr->connected()) {
                        std::string ignored;
                        int curRes = 0;
                        if (!(vr->getAppInt(appid, "resolutionOverride", curRes) && curRes > 0) && targetPx > 0) {
                            vr->setAppInt(appid, "resolutionOverride", targetPx, ignored);
                        }
                        int curHz = 0;
                        if (!(vr->getAppInt(appid, "preferredRefreshRate", curHz) && curHz > 0) && hz > 0) {
                            vr->setAppInt(appid, "preferredRefreshRate", hz, ignored);
                        }
                    }
                    syncValveSharpeningForApp(db, appid, live);
                }
            }
            db.save(nullptr);
        }

        postResult([this, appid, wantFlat, ok, err, verified, flatCfg, live] {
            enableBusy_ = false;
            db_.load();
            if (!ok) {
                setStatus(StatusLine::Error, "Mode switch failed: " + err);
                return;
            }
            if (GameInfo* gi = findGame(appid)) {
                gi->launchOptions = verified;
                gi->launchOptionsKnown = true;
                gi->enabled = launchOptionsEnabled(verified);
                gi->flatRes = wantFlat ? db_.flatRes(appid, "1920x1080") : std::string("Default");
            }
            if (selected_ == appid) {
                if (wantFlat) flatLive_ = flatCfg;
                else live_ = live;
            }
            refreshCompositorLease(nowMs_, true);
            setStatus(StatusLine::Ok,
                      wantFlat ? "Switched to Flat Theater VRS (1080p) \xC2\xB7 Click Launch for flat DX11"
                               : "Switched to 3D VR Super-Resolution \xC2\xB7 Click Launch for SteamVR");
        });
    });
}

void HudApp::setFavorite(uint32_t appid, bool fav) {
    if (!appid) return;
    GameInfo* g = findGame(appid);
    if (!g || g->favorite == fav) return;
    std::string name = g->name;
    g->favorite = fav;
    db_.setFavorite(appid, fav);
    db_.save(nullptr);
    sortLibraryGames(games_);
    setStatus(StatusLine::Ok, fav ? ("Pinned " + name + " to Favorites") : ("Unpinned " + name + " from Favorites"));
}

void HudApp::toggleFavorite(uint32_t appid) {
    if (const GameInfo* g = findGame(appid)) {
        setFavorite(appid, !g->favorite);
    }
}

bool HudApp::isGithubReleaseInstall() const {
    if (!parseSemverTag(appVersion).valid) return false;
    if (isReleaseBuild()) return true;
    if (const char* envV = std::getenv("SF_VR_RELEASE_VERSION_OVERRIDE"); envV && envV[0]) return true;
    return appVersion != buildVersion();
}

std::string HudApp::effectiveInstalledTag() const {
    Semver sv = parseSemverTag(appVersion);
    if (!sv.valid) return appVersion;
    std::string tag = strfmt("v%d.%d.%d", sv.major, sv.minor, sv.patch);
    if (!sv.prerelease.empty()) tag += "-" + sv.prerelease;
    return tag;
}

void HudApp::setSettingsOpen(bool open) {
    settingsOpen_ = open;
}

void HudApp::setAutoStart(bool enable) {
    if (autoStartBusy_) return;
    autoStart_ = enable;
    db_.setAutoStart(enable);
    db_.save(nullptr);

    std::string vrErr;
    if (vr_ && vr_->connected()) {
        vr_->setAutoLaunch(enable, vrErr);
    }
    if (!svc_) {
        setStatus(StatusLine::Ok, enable ? "Auto-start on boot enabled" : "Auto-start on boot disabled");
        return;
    }

    autoStartBusy_ = true;
    ServiceControlClient* svc = svc_;
    post([this, svc, enable] {
        std::string err;
        bool ok = svc->setServiceAutoStart(enable, err);
        postResult([this, enable, ok, err] {
            autoStartBusy_ = false;
            if (!ok) {
                setStatus(StatusLine::Error, "Auto-start update failed: " + err);
            } else {
                setStatus(StatusLine::Ok, enable ? "Auto-start on system boot enabled"
                                                 : "Auto-start on system boot disabled");
            }
        });
    });
}

void HudApp::setAutoUpdate(bool enable) {
    autoUpdate_ = enable;
    db_.setAutoUpdate(enable);
    db_.save(nullptr);
    setStatus(StatusLine::Ok, enable ? "Auto-update on startup enabled" : "Auto-update on startup disabled");
}

void HudApp::unloadApp() {
    flushLive();
    finalizeBugReportSyncOnExit();
    // Stop ephemeral runtime heartbeats cleanly while preserving 100% of game settings, LaunchOptions,
    // live_*.ini, flat/*/live.ini, steamvr.vrsettings, and Source boost configs!
    if (leasePublishedActive_) {
        revokeCompositorLease(paths_);
        leasePublishedActive_ = false;
    }
    revokeTheaterCompositorLease(paths_);
    flatSessions_.closeAll();
    if (vr_) vr_->hideDashboardOverlay();
    if (svc_) {
        std::string ignored;
        svc_->requestStopService(ignored);
    }
    unloadRequested_ = true;
    setStatus(StatusLine::Info, "Unloading SRL daemon (game settings preserved)\xE2\x80\xA6");
}

double HudApp::bugReportRemainingSec(double nowMs) const {
    if (!bugReportActive_) return 0.0;
    double elapsedSec = (bugReportStartMs_ > -1e8 && nowMs >= bugReportStartMs_)
                            ? (nowMs - bugReportStartMs_) * 1e-3
                            : 0.0;
    double rem = static_cast<double>(kBugReportMaxDurationSec) - elapsedSec;
    return rem > 0.0 ? rem : 0.0;
}

void HudApp::startBugReport() {
    if (bugReportActive_ || bugReportBusy_) return;
    if (db_.bugReportActive(false)) {
        db_.setBugReportActive(false);
        db_.save(nullptr);
    }
    uint32_t curActive = (vr_ && vr_->connected()) ? vr_->activeSceneAppId() : activeAppId_;
    std::string err;
    if (!startBugReportSession(paths_, selected_, curActive, appVersion, bugReportMeta_, &err)) {
        bugReportError_ = err;
        setStatus(StatusLine::Error, "Bug report start failed: " + err);
        return;
    }
    bugReportActive_ = true;
    bugReportStartMs_ = nowMs_;
    bugReportLastSampleMs_ = -1e9;
    bugReportCompPrev_ = {};
    bugReportSeenPids_.clear();
    bugReportError_.clear();
    lastBugReportRecovered_ = false;
    tickBugReport(nowMs_);
    setStatus(StatusLine::Ok, "Bug report recording started (5 min max \xC2\xB7 Stop & Save writes to Downloads)");
}

void HudApp::stopBugReport(const std::string& reason) {
    if (!bugReportActive_ || bugReportBusy_) return;
    bugReportActive_ = false;
    bugReportBusy_ = true;
    bugReportError_.clear();

    BugReportBuildOptions opts{};
    opts.paths = paths_;
    opts.reason = reason;
    opts.appVersion = appVersion;
    opts.selectedAppId = selected_;
    opts.activeAppId = (vr_ && vr_->connected()) ? vr_->activeSceneAppId() : activeAppId_;
    opts.activePid = (vr_ && vr_->connected()) ? vr_->activeScenePid() : 0u;
    opts.flatAppId = flatSessions_.activeFlatAppId();
    opts.startedEpoch = bugReportMeta_.startedEpoch;
    opts.origBootId = bugReportMeta_.bootId;
    opts.skipSystemCommands = bugReportSkipSysCmds_;

    post([this, opts, reason] {
        BugReportResult res = finalizeBugReportZip(opts);
        postResult([this, res, reason] {
            bugReportBusy_ = false;
            if (res.ok) {
                lastBugReportZip_ = res.zipPath;
                lastBugReportBytes_ = res.zipBytes;
                lastBugReportRecovered_ = res.recovered;
                bugReportError_.clear();
                std::string prefix = (reason == "auto_5min_limit")
                                         ? "5-min limit reached \xC2\xB7 Saved Downloads/"
                                         : "Bug report saved \xE2\x86\x92 Downloads/";
                setStatus(StatusLine::Ok, prefix + baseName(res.zipPath));
            } else {
                bugReportError_ = res.error;
                setStatus(StatusLine::Error, "Bug report failed: " + res.error);
            }
        });
    });
}

void HudApp::finalizeBugReportSyncOnExit() {
    if (!bugReportActive_) return;
    bugReportActive_ = false;
    jobs_.waitIdle();
    BugReportBuildOptions opts{};
    opts.paths = paths_;
    opts.reason = "app_shutdown";
    opts.appVersion = appVersion;
    opts.selectedAppId = selected_;
    opts.activeAppId = (vr_ && vr_->connected()) ? vr_->activeSceneAppId() : activeAppId_;
    opts.activePid = (vr_ && vr_->connected()) ? vr_->activeScenePid() : 0u;
    opts.flatAppId = flatSessions_.activeFlatAppId();
    opts.startedEpoch = bugReportMeta_.startedEpoch;
    opts.origBootId = bugReportMeta_.bootId;
    opts.skipSystemCommands = bugReportSkipSysCmds_;
    BugReportResult res = finalizeBugReportZip(opts);
    if (res.ok) {
        lastBugReportZip_ = res.zipPath;
        lastBugReportBytes_ = res.zipBytes;
    }
}

void HudApp::tickBugReport(double nowMs) {
    if (!bugReportActive_) return;
    double elapsedMs = (bugReportStartMs_ > -1e8 && nowMs >= bugReportStartMs_)
                           ? (nowMs - bugReportStartMs_)
                           : 0.0;
    uint64_t nowEpoch = static_cast<uint64_t>(std::time(nullptr));
    if (elapsedMs >= kBugReportMaxDurationMs ||
        (bugReportMeta_.deadlineEpoch > 0 && nowEpoch >= bugReportMeta_.deadlineEpoch)) {
        stopBugReport("auto_5min_limit");
        return;
    }
    if (bugReportLastSampleMs_ > -1e8 && (nowMs - bugReportLastSampleMs_) < kBugReportSamplePeriodMs) {
        return;
    }
    bugReportLastSampleMs_ = nowMs;

    uint32_t curActive = activeAppId_;
    uint32_t curPid = 0;
    CompositorSample cs{};
    CompositorRates cr{};
    TrustedGazeObservation gazeObs{};
    if (vr_ && vr_->connected()) {
        curActive = vr_->activeSceneAppId();
        curPid = vr_->activeScenePid();
        if (vr_->sampleCompositor(cs)) {
            cs.tMs = nowMs;
            cr = computeRates(bugReportCompPrev_, cs);
            bugReportCompPrev_ = cs;
        }
        (void)vr_->sampleTrustedEyeGaze(gazeObs);
    }
    uint32_t flatId = flatSessions_.activeFlatAppId();
    HwTelemetry hw = readHwTelemetry(paths_.sysfsRoot);
    LayerTelemetry lt = readLayerTelemetry(paths_, curActive ? curActive : selected_);
    const bool freshLt = lt.valid && lt.ageSec < 3.0;
    FlatLayerTelemetry ft = flatId ? readFlatLayerTelemetry(paths_, flatId) : FlatLayerTelemetry{};

    BugReportSamplePoint pt{};
    pt.tElapsedSec = elapsedMs * 1e-3;
    pt.wallEpoch = nowEpoch;
    pt.activeAppId = curActive;
    pt.activePid = curPid;
    pt.flatAppId = flatId;
    pt.fps = cr.valid ? cr.presentFps : (freshLt ? lt.fps : ft.presentFps);
    pt.reprojPct = (cr.valid && cr.presentFps > 0.5) ? std::min(100.0, 100.0 * cr.reprojFps / cr.presentFps) : 0.0;
    pt.drops = cr.valid ? cr.droppedTotal : cs.dropped;
    pt.appGpuMs = cr.valid ? cr.gpuMs : static_cast<double>(cs.gpuMs);
    pt.layerEndframeMs = freshLt ? lt.lastEndframeMs : 0.0;
    pt.layerMode = freshLt ? lt.mode : std::string();
    pt.vrsSelected = ft.selectedInstances;
    pt.vphW = hw.totalW;
    pt.gpuW = hw.gpuW;
    pt.cpuW = hw.cpuW;
    pt.npuW = hw.npuW;
    pt.gpuMhz = hw.gpuMhz;
    pt.gpuTempC = hw.gpuTempC;
    pt.fanRpm = hw.fanRpm;
    pt.eyetrackActive = gazeObs.valid;
    pt.calibEpoch = gazeObs.calibEpoch;
    (void)appendBugReportSample(paths_, pt);

    if (curPid > 0 && bugReportSeenPids_.size() < 16 &&
        std::find(bugReportSeenPids_.begin(), bugReportSeenPids_.end(), curPid) == bugReportSeenPids_.end()) {
        bugReportSeenPids_.push_back(curPid);
        HudPaths pCopy = paths_;
        post([pCopy, curActive, curPid] {
            captureBugReportProcessSnapshot(pCopy, PrivacyScrubber::fromSteamEnvironment(pCopy), curActive, curPid);
        });
    }
}

void HudApp::checkForUpdates(bool startupAuto) {
    if (!updater_) {
        updateState_ = UpdateState::Error;
        updateError_ = "Update client unavailable";
        if (!startupAuto) setStatus(StatusLine::Error, updateError_);
        return;
    }
    if (updateState_ == UpdateState::Checking || updateState_ == UpdateState::Installing ||
        updateState_ == UpdateState::InstalledRestarting) {
        return;
    }
    updateState_ = UpdateState::Checking;
    updateError_.clear();
    ReleaseUpdateClient* updater = updater_;
    std::string repo = githubRepo_;
    post([this, updater, repo, startupAuto] {
        GithubReleaseInfo rel = updater->fetchLatestRelease(repo);
        postResult([this, rel, startupAuto] {
            if (!rel.ok) {
                updateState_ = UpdateState::Error;
                updateError_ = rel.error.empty() ? std::string("Failed to query GitHub Releases") : rel.error;
                if (!startupAuto) setStatus(StatusLine::Error, updateError_);
                return;
            }
            latestRelease_ = rel;
            if (rel.draft || rel.prerelease) {
                updateState_ = UpdateState::UpToDate;
                if (!startupAuto) setStatus(StatusLine::Ok, "No newer stable GitHub release found");
                return;
            }
            const bool installedSemver = parseSemverTag(appVersion).valid;
            const bool newer = installedSemver && isNewerReleaseTag(appVersion, rel.tagName);
            if (newer) {
                updateState_ = UpdateState::Available;
                const bool anyGameRunning = (activeAppId_ != 0u) ||
                                            (vr_ && vr_->connected() && vr_->activeSceneAppId() != 0u) ||
                                            hasActiveFlatVrs();
                if (startupAuto && autoUpdate_ && !anyGameRunning) {
                    installAvailableUpdate();
                } else {
                    setStatus(StatusLine::Info,
                              "Update " + rel.tagName + " available on GitHub \xE2\x80\x94 open Settings to install");
                }
            } else {
                updateState_ = UpdateState::UpToDate;
                if (!startupAuto) {
                    setStatus(StatusLine::Ok, installedSemver
                                                  ? ("Up to date (" + effectiveInstalledTag() + ")")
                                                  : ("Latest GitHub release is " + rel.tagName + " (running local build)"));
                }
            }
        });
    });
}

void HudApp::installAvailableUpdate() {
    if (!updater_ || updateState_ != UpdateState::Available || !latestRelease_.ok) return;
    updateState_ = UpdateState::Installing;
    updateError_.clear();
    setStatus(StatusLine::Info, "Downloading & verifying " + latestRelease_.tagName + "\xE2\x80\xA6");

    ReleaseUpdateClient* updater = updater_;
    ServiceControlClient* svc = svc_;
    GithubReleaseInfo rel = latestRelease_;
    std::string prefix = paths_.installPrefixHost();
    std::string steamRoot = paths_.steamRoot;
    bool keepAutoStart = autoStart_;

    post([this, updater, svc, rel, prefix, steamRoot, keepAutoStart] {
        std::string err;
        bool ok = updater->downloadAndInstallRelease(rel, prefix, steamRoot, err);
        if (ok && svc) {
            std::string svcErr;
            svc->requestRestartAfterUpdate(keepAutoStart, svcErr);
        }
        postResult([this, ok, err, rel, prefix] {
            if (!ok) {
                updateState_ = UpdateState::Error;
                updateError_ = err;
                setStatus(StatusLine::Error, "Update failed: " + err);
                return;
            }
            updatedBinaryPath_ = joinPath(prefix, "bin/sf_vr_hud");
            updateState_ = UpdateState::InstalledRestarting;
            restartIntoUpdate_ = true;
            setStatus(StatusLine::Ok, "Updated to " + rel.tagName + " \xE2\x80\x94 restarting\xE2\x80\xA6");
        });
    });
}

void HudApp::noteAppLaunched(uint32_t appid, uint64_t epochSec) {
    if (!appid) return;
    if (epochSec == 0ULL) {
        std::time_t nowT = std::time(nullptr);
        if (nowT > 0) epochSec = static_cast<uint64_t>(nowT);
    }
    if (epochSec == 0ULL) return;
    db_.setLastPlayed(appid, epochSec);
    db_.save(nullptr);
    if (GameInfo* g = findGame(appid)) {
        if (epochSec > g->lastPlayed) {
            g->lastPlayed = epochSec;
            sortLibraryGames(games_);
        }
    }
}

void HudApp::writeLiveNow() {
    std::string err;
    liveDirty_ = false;
    lastLiveWriteMs_ = nowMs_;
    if (!writeLiveConfigs(paths_, selected_, live_, &err)) {
        setStatus(StatusLine::Error, "Live config not written: " + err);
        return;
    }
    liveFromAppFile_ = selected_ != 0;
    if (selected_ != 0) {
        const GameInfo* g = selectedGame();
        bool isEnabled = g ? g->enabled : launchOptionsEnabled(db_.lastKnownLaunchOptions(selected_));
        if (isEnabled) {
            syncValveSharpeningForApp(db_, selected_, live_);
            db_.save(nullptr);
        }
    }
    refreshCompositorLease(nowMs_, true);
    setStatus(StatusLine::Ok, selected_ ? strfmt("Live \xE2\x86\x92 live_%u.ini (hot-reload \xE2\x89\xA4 250 ms)", selected_)
                                        : std::string("Live \xE2\x86\x92 live.ini (global default)"));
}

void HudApp::captureStockVideoIfNeeded(ProfilesDb& db, uint32_t appid) {
    if (!appid || db.hasStockVideo(appid)) return;
    int diskRes = 3024, diskHz = 90, diskSharp = 0;
    bool hadRes = false, hadHz = false, hadSharp = false;
    readDiskSteamVrVideo(paths_, appid, diskRes, diskHz, &hadRes, &hadHz, &diskSharp, &hadSharp);
    if (vr_ && vr_->connected()) {
        int v = 0;
        if (vr_->getAppInt(appid, "resolutionOverride", v) && v > 0) {
            hadRes = true;
            diskRes = v;
        }
        if (vr_->getAppInt(appid, "preferredRefreshRate", v) && v > 0) {
            hadHz = true;
            diskHz = v;
        }
        if (vr_->getAppInt(appid, "sharpeningOverride", v) && v > 0) {
            hadSharp = true;
            diskSharp = v;
        }
    }
    db.recordStockVideo(appid, hadRes, diskRes, hadHz, diskHz, hadSharp, diskSharp);
}

void HudApp::restoreStockVideoIfRecorded(ProfilesDb& db, uint32_t appid) {
    bool hadRes = false, hadHz = false, hadSharp = false;
    int origRes = 0, origHz = 0, origSharp = 0;
    if (!appid || !db.getStockVideo(appid, hadRes, origRes, hadHz, origHz, &hadSharp, &origSharp)) return;
    bool restored = false;
    if (vr_ && vr_->connected()) {
        std::string ignored;
        if (hadRes && origRes > 0) vr_->setAppInt(appid, "resolutionOverride", origRes, ignored);
        else vr_->removeAppKey(appid, "resolutionOverride", ignored);
        if (hadHz && origHz > 0) vr_->setAppInt(appid, "preferredRefreshRate", origHz, ignored);
        else vr_->removeAppKey(appid, "preferredRefreshRate", ignored);
        if (hadSharp && origSharp > 0) vr_->setAppInt(appid, "sharpeningOverride", origSharp, ignored);
        else vr_->removeAppKey(appid, "sharpeningOverride", ignored);
        restored = true;
    } else {
        restored = restoreDiskSteamVrVideo(paths_, appid, hadRes, origRes, hadHz, origHz, hadSharp, origSharp);
    }
    if (restored || paths_.steamvrSettingsCandidates().empty()) {
        db.clearStockVideo(appid);
    }
}

void HudApp::syncValveSharpeningForApp(ProfilesDb& db, uint32_t appid, const LiveConfig& live) {
    if (!appid || !vr_ || !vr_->connected()) return;
    captureStockVideoIfNeeded(db, appid);
    bool usesCompFuse = (live.getExtraInt("compfuse", 0) != 0) || (baseMode(live.mode) == "passthru");
    // 2 = Force OFF so Valve's built-in SGSR never double-sharpens on top of 2-pass In-Layer SRL;
    // 1 = Force ON when 1-Pass Fuse is active so vrcompositor dispatches DrawSceneFoveated into our fused shader.
    int desired = usesCompFuse ? kValveSharpeningForceOn : kValveSharpeningForceOff;
    std::string ignored;
    vr_->setAppInt(appid, "sharpeningOverride", desired, ignored);
}

void HudApp::setLive(const LiveConfig& c, bool final) {
    if (!requireUpscalerEnabled()) return;
    LiveConfig n = c;
    if (modeIsSplit(n.mode)) n.mode = baseMode(n.mode);
    n.roi = clampRoi(n.roi);
    n.sharpness = clampSharpness(n.sharpness);
    n.hud = n.hud ? 1 : 0;
    if (!(n == live_) || final) {
        live_ = n;
        liveDirty_ = true;
    }
    if (liveDirty_ && (final || nowMs_ - lastLiveWriteMs_ >= 120.0)) writeLiveNow();
}

void HudApp::setTargetPx(int px) {
    if (!selected_) {
        setStatus(StatusLine::Error, "Select a game to set its SteamVR resolutionOverride");
        return;
    }
    if (!requireUpscalerEnabled()) return;
    if (baseMode(live_.mode) == "passthru") {
        setStatus(StatusLine::Info, "Turn off 1-Pass Fuse to choose a 2-Pass Display res");
        return;
    }
    captureStockVideoIfNeeded(db_, selected_);
    db_.save(nullptr);
    std::string err = "SteamVR not connected";
    if (!vr_ || !vr_->connected() || !vr_->setAppInt(selected_, "resolutionOverride", px, err)) {
        setStatus(StatusLine::Error, "resolutionOverride not set: " + err);
        return;
    }
    targetPx_ = px;
    hasResOverride_ = true;
    if (GameInfo* g = findGame(selected_)) {
        g->targetPx = px;
        g->hasResOverride = true;
    }
    if (live_.renderPx > 0 && px > 0) {
        LiveConfig c = live_;
        double raw = std::round((static_cast<double>(c.renderPx) / static_cast<double>(px)) * 10000.0) / 10000.0;
        c.scale = std::min(1.0, std::max(0.35, raw));
        writeLiveConfigs(paths_, selected_, c, nullptr);
        live_ = c;
    }
    setStatus(StatusLine::Ok, strfmt("SteamVR steam.app.%u resolutionOverride=%d (next launch)", selected_, px));
}

void HudApp::setHz(int hz) {
    if (!selected_) {
        setStatus(StatusLine::Error, "Select a game to set its SteamVR preferredRefreshRate");
        return;
    }
    if (!requireUpscalerEnabled()) return;
    captureStockVideoIfNeeded(db_, selected_);
    db_.save(nullptr);
    std::string err = "SteamVR not connected";
    if (!vr_ || !vr_->connected() || !vr_->setAppInt(selected_, "preferredRefreshRate", hz, err)) {
        setStatus(StatusLine::Error, "preferredRefreshRate not set: " + err);
        return;
    }
    hz_ = hz;
    if (GameInfo* g = findGame(selected_)) g->hz = hz;
    setStatus(StatusLine::Ok, strfmt("SteamVR steam.app.%u preferredRefreshRate=%d (next launch)", selected_, hz));
}

static std::string buildAppLaunchOpts(const HudPaths& paths, uint32_t appid, GameRuntime runtime,
                                      SfEngineProfile engineProfile, bool cpuAffinity, bool gameBoost,
                                      bool fdm, const LiveConfig& live) {
    bool enableVkOpt = (runtime == GameRuntime::OpenVrLegacy) &&
                       (live.getExtraInt("msrtss", 0) >= 2 ||
                        (engineProfile == SF_ENGINE_SOURCE_DXVK9 && live.getExtraInt("alphass", 1) != 0));
    bool enableFdm = (runtime == GameRuntime::LeptonAndroid) && (fdm || live.getExtraInt("fdm", 0) != 0);
    int diskSceneVrs = appid ? readLiveConfig(paths, appid).getExtraInt("scenevrs", 0) : 0;
    int sceneVrs = live.getExtraInt("scenevrs", diskSceneVrs);
    bool enableSceneVrs = (runtime == GameRuntime::OpenVrLegacy || runtime == GameRuntime::HostProton) && (sceneVrs > 0);
    return buildLaunchOptions(paths, appid, runtime, cpuAffinity, gameBoost, enableVkOpt, engineProfile, enableFdm,
                              enableSceneVrs);
}

void HudApp::applyPreset(int index) {
    if (!requireUpscalerEnabled()) return;
    std::vector<const Preset*> presets = curatedPresetsForApp(selected_);
    if (index < 0 || static_cast<size_t>(index) >= presets.size()) return;
    const Preset& p = *presets[static_cast<size_t>(index)];
    GameInfo* g = findGame(selected_);
    if (g) {
        if (p.fdm >= 0) {
            g->fdm = (p.fdm != 0);
            db_.setFdm(selected_, g->fdm);
        }
        if (p.affinity >= 0) {
            g->cpuAffinity = (p.affinity != 0);
            db_.setCpuAffinity(selected_, g->cpuAffinity);
        }
    }
    setLive(presetLiveConfig(p, live_), true);
    bool liveOk = status_.kind != StatusLine::Error;
    std::string vrNote;
    if (selected_) {
        if (vr_ && vr_->connected()) {
            captureStockVideoIfNeeded(db_, selected_);
            std::string e1, e2;
            bool ok1 = vr_->setAppInt(selected_, "resolutionOverride", p.targetPx, e1);
            bool ok2 = vr_->setAppInt(selected_, "preferredRefreshRate", p.hz, e2);
            if (!g || g->enabled) syncValveSharpeningForApp(db_, selected_, live_);
            db_.save(nullptr);
            if (ok1) {
                targetPx_ = p.targetPx;
                hasResOverride_ = true;
            }
            if (ok2) hz_ = p.hz;
            if (g) {
                g->targetPx = targetPx_;
                g->hz = hz_;
                if (ok1) g->hasResOverride = true;
            }
            vrNote = (ok1 && ok2) ? strfmt(" \xC2\xB7 SteamVR %d px @ %d Hz on next launch", p.targetPx, p.hz)
                                  : " \xC2\xB7 SteamVR settings failed: " + (ok1 ? e2 : e1);
        } else {
            db_.save(nullptr);
            vrNote = " \xC2\xB7 SteamVR offline: resolution/refresh not applied";
        }
    }
    if (g && p.hasBoostPreset && g->supportsBoostCfg) {
        setGameBoostPreset(p.boostPreset);
    } else if (g && g->enabled && (lo_ || (g->appid == kBeatSaberAppId && p.msaa > 0)) &&
               (p.fdm >= 0 || p.affinity >= 0 || p.scenevrs >= 0 || (g->appid == kBeatSaberAppId && p.msaa > 0))) {
        HudPaths paths = paths_;
        uint32_t appid = g->appid;
        std::string installDir = g->installDir;
        GameRuntime runtime = g->runtime;
        SfEngineProfile engProf = g->engineProfile;
        bool cpuAffinity = g->cpuAffinity;
        bool fdm = g->fdm;
        bool gameBoost = g->supportsBoostCfg && g->gameBoost;
        int bsMsaa = p.msaa;
        LiveConfig liveSnap = live_;
        LaunchOptionsClient* lo = lo_;
        post([this, paths, appid, installDir, runtime, engProf, cpuAffinity, fdm, gameBoost, bsMsaa, liveSnap, lo] {
            if (appid == kBeatSaberAppId && bsMsaa > 0) {
                applyBeatSaberSettings(paths.steamRoot, installDir, true, nullptr, bsMsaa);
            }
            ProfilesDb db(paths.profilesJson());
            db.load();
            db.setFdm(appid, fdm);
            db.setCpuAffinity(appid, cpuAffinity);
            std::string cur, verified, loErr;
            bool updatedLo = false;
            if (lo) {
                std::string newOpts = buildAppLaunchOpts(paths, appid, runtime, engProf, cpuAffinity, gameBoost, fdm, liveSnap);
                updatedLo = lo->get(appid, cur, loErr) && lo->set(appid, newOpts, verified, loErr);
                if (updatedLo) db.recordEnabled(appid, cur, newOpts);
            }
            db.save(nullptr);
            postResult([this, appid, fdm, updatedLo, verified] {
                db_.load();
                if (GameInfo* game = findGame(appid)) {
                    game->fdm = fdm;
                    if (updatedLo) {
                        game->launchOptions = verified;
                        game->launchOptionsKnown = true;
                    }
                }
            });
        });
    }
    if (liveOk) setStatus(vrNote.find("failed") == std::string::npos && vrNote.find("offline") == std::string::npos
                              ? StatusLine::Ok
                              : StatusLine::Error,
                          std::string("Preset \xE2\x80\x9C") + p.title + "\xE2\x80\x9D applied" + vrNote);
}

void HudApp::setEnabled(bool enable) {
    const GameInfo* g = selectedGame();
    if (!g || !g->supported() || enableBusy_) return;
    enableBusy_ = true;
    if (!enable && launchLockAppId_ == g->appid) {
        launchLockAppId_ = 0;
        launchLockUntilMs_ = -1e9;
        launchMinimizePending_ = false;
    }
    const bool isFlat = usesFlatTheaterBroker(g->runtime);
    const bool hadActiveFlat = isFlat && (flatSessions_.activeFlatAppId() == g->appid);
    if (!enable && isFlat) {
        // Immediately revoke active gaze packet on the UI thread so pending submissions go 1x1 right away!
        flatSessions_.revokeApp(paths_, g->appid);
        SfFlatConfig offCfg = flatLive_;
        offCfg.enabled = false;
        offCfg.mode = SF_FLAT_MODE_OFF;
        writeFlatLiveConfig(paths_, g->appid, offCfg, nullptr);
        flatLive_ = offCfg;
    }
    setStatus(StatusLine::Info,
              enable ? "Enabling upscale & optimizations\xE2\x80\xA6"
                     : "Restoring stock Launch Options & settings\xE2\x80\xA6");
    HudPaths paths = paths_;
    LiveConfig live = live_;
    SfFlatConfig flatCfg = flatLive_;
    uint32_t appid = g->appid;
    std::string installDir = g->installDir;
    GameRuntime runtime = g->runtime;
    SfEngineProfile engProf = g->engineProfile;
    bool cpuAffinity = g->cpuAffinity;
    bool fdm = g->fdm;
    bool supportsBoost = g->supportsBoostCfg;
    GameBoostPreset boostPreset = supportsBoost ? g->boostPreset : GameBoostPreset::Off;
    bool gameBoost = supportsBoost && (boostPreset != GameBoostPreset::Off);
    int targetPx = targetPx_ > 0 ? targetPx_ : 3024;
    int hz = hz_;
    LaunchOptionsClient* lo = lo_;
    SteamVrBridge* vr = vr_;
    post([this, paths, live, flatCfg, appid, installDir, runtime, engProf, cpuAffinity, fdm, supportsBoost, boostPreset, gameBoost, targetPx, hz, lo, vr, enable, isFlat, hadActiveFlat] () mutable {
        std::string err, verified, exitBsBackup;
        bool ok = false;
        bool setResOk = false;
        ProfilesDb db(paths.profilesJson());
        db.load();
        bool effFdm = fdm || db.fdm(appid, false) || readLiveConfig(paths, appid).getExtraInt("fdm", 0) != 0;
        if (enable) {
            if (!isFlat && appid == kBeatSaberAppId && supportsBoost && boostPreset == GameBoostPreset::Off) {
                boostPreset = (beatSaberMsaaFromLive(live) >= 2) ? GameBoostPreset::Quality : GameBoostPreset::Perf;
                gameBoost = true;
            }
            if (isFlat) {
                flatCfg.enabled = true;
                if (flatCfg.mode == SF_FLAT_MODE_OFF) {
                    flatCfg.mode = flatCfg.eyetrack ? SF_FLAT_MODE_THEATER_VRS : SF_FLAT_MODE_FIXED;
                }
                StageResult st = ensureLayersStaged(paths);
                std::string newOpts = buildLaunchOptions(paths, appid, GameRuntime::FlatTheater, cpuAffinity, false, false, engProf);
                std::string cur;
                if (!st.error.empty()) {
                    err = "layer staging: " + st.error;
                } else if (!st.flatVrsLayer) {
                    err = std::string("layer staging: missing ") + kVkFlatVrsSoName;
                } else if (!lo) {
                    err = "Steam CEF client unavailable";
                } else if (writeFlatLiveConfig(paths, appid, flatCfg, &err) &&
                           lo->get(appid, cur, err) &&
                           lo->set(appid, newOpts, verified, err)) {
                    ok = true;
                    err.clear();
                    db.recordEnabled(appid, cur, newOpts);
                    // Unlock 1920x1080 (or user-selected flat_res) via Steam PerAppId ResolutionOverride!
                    std::string curFlatRes = "Default", resErr, verRes;
                    bool haveBackup = db.hasOrigFlatRes(appid);
                    if (!haveBackup && lo->getResolutionOverride(appid, curFlatRes, resErr)) {
                        db.recordOrigFlatRes(appid, curFlatRes);
                        haveBackup = true;
                    }
                    if (haveBackup) {
                        std::string wantFlatRes = db.flatRes(appid, "1920x1080");
                        if (lo->setResolutionOverride(appid, wantFlatRes, verRes, resErr) &&
                            (verRes == wantFlatRes || verRes.empty())) {
                            db.setFlatRes(appid, wantFlatRes);
                        }
                    }
                    db.save(nullptr);
                }
            } else {
                captureStockVideoIfNeeded(db, appid);
                if (live.renderPx <= 0) live.renderPx = 1728;
                if (targetPx > 0) {
                    double raw = std::round((static_cast<double>(live.renderPx) / static_cast<double>(targetPx)) * 10000.0) / 10000.0;
                    live.scale = std::min(1.0, std::max(0.35, raw));
                }
                StageResult st = ensureLayersStaged(paths);
                std::string newOpts = buildAppLaunchOpts(paths, appid, runtime, engProf, cpuAffinity, gameBoost, effFdm, live);
                std::string cur;
                if (!st.error.empty()) {
                    // Never point Launch Options at a layer that failed to stage.
                    err = "layer staging: " + st.error;
                } else if (runtime == GameRuntime::OpenVrLegacy && !st.openvrShim) {
                    err = std::string("layer staging: missing ") + kOpenVrShimSoName;
                } else if (!lo) {
                    err = "Steam CEF client unavailable";
                } else if (writeLiveConfigs(paths, appid, live, nullptr) && lo->get(appid, cur, err) &&
                           lo->set(appid, newOpts, verified, err)) {
                    ok = true;
                    err.clear();
                    db.recordEnabled(appid, cur, newOpts);
                    if (vr && vr->connected()) {
                        std::string ignored;
                        int curRes = 0;
                        if (vr->getAppInt(appid, "resolutionOverride", curRes) && curRes > 0) {
                            setResOk = true;
                        } else if (targetPx > 0 && vr->setAppInt(appid, "resolutionOverride", targetPx, ignored)) {
                            setResOk = true;
                        }
                        int curHz = 0;
                        if (!(vr->getAppInt(appid, "preferredRefreshRate", curHz) && curHz > 0) && hz > 0) {
                            vr->setAppInt(appid, "preferredRefreshRate", hz, ignored);
                        }
                    }
                    syncValveSharpeningForApp(db, appid, live);
                    if (supportsBoost) {
                        if (appid == kBeatSaberAppId && boostPreset != GameBoostPreset::Off) {
                            unlink(bsPendingExitRestorePath(paths).c_str());
                        }
                        applyTitleBoostPreset(paths, appid, installDir, boostPreset, nullptr);
                        db.setGameBoostPreset(appid, boostPreset);
                    }
                    db.save(nullptr);
                }
                if (!ok) writeFileAtomic(joinPath(paths.sharedHost(), strfmt("launch_options_%u.txt", appid)), newOpts + "\n", 0644);
            }
        } else {
            std::string orig = db.origLaunchOptions(appid);
            if (hasAnySrlLaunchMarker(orig)) orig = stripSrlLaunchOptions(orig);
            if (lo) {
                std::string cur, getErr;
                if (!db.hasOrig(appid) && lo->get(appid, cur, getErr) && hasAnySrlLaunchMarker(cur)) {
                    orig = stripSrlLaunchOptions(cur);
                }
                if (lo->set(appid, orig, verified, err)) {
                    ok = true;
                }
            } else {
                err = "Steam CEF client unavailable";
            }
            // Always mirror immediately to on-disk localconfig.vdf as well (Steam CEF debounces VDF flush by ~2s)
            bool diskRestored = restoreDiskLocalConfigLaunchOptions(paths, appid, orig);
            if (!ok && diskRestored) {
                verified = orig;
                ok = true;
                err.clear();
            }
            if (ok) {
                db.recordDisabled(appid);
                // Always clean up BOTH Flat and VR overrides (hybrid titles can be disabled from either tab!)
                if (db.hasOrigFlatRes(appid)) {
                    std::string origFlatRes = db.origFlatRes(appid);
                    std::string verRes, resErr;
                    bool cefOk = lo && lo->setResolutionOverride(appid, origFlatRes, verRes, resErr) &&
                                 (verRes == origFlatRes || verRes.empty());
                    bool diskOk = restoreDiskLocalConfigFlatRes(paths, appid, origFlatRes);
                    if (cefOk || diskOk) {
                        db.clearOrigFlatRes(appid);
                    }
                }
                if (db.hasStockVideo(appid)) {
                    restoreStockVideoIfRecorded(db, appid);
                }
                if (!isFlat) {
                    if (appid == kBeatSaberAppId && vr && vr->connected() && vr->activeSceneAppId() == appid) {
                        exitBsBackup = captureBeatSaberBackupText(paths.steamRoot, installDir);
                        if (!exitBsBackup.empty()) {
                            writeFileAtomic(bsPendingExitRestorePath(paths), exitBsBackup, 0644, nullptr);
                        }
                    }
                    if (supportsBoost || appid == kBeatSaberAppId || !findSourceBoostCfgDir(installDir).empty()) {
                        applyTitleBoostPreset(paths, appid, installDir, GameBoostPreset::Off, nullptr);
                    }
                    db.setGameBoostPreset(appid, GameBoostPreset::Off);
                    if (runtime != GameRuntime::LeptonAndroid && vr && vr->connected() && vr->activeSceneAppId() == appid) {
                        uint32_t pid = vr->activeScenePid();
                        if (pid > 0) applyProcessThreadAffinity(pid, false);
                    }
                } else if (appid == kBeatSaberAppId) {
                    applyBeatSaberBoostPreset(paths.steamRoot, installDir, GameBoostPreset::Off, nullptr);
                }
                db.save(nullptr);
            }
        }
        postResult([this, ok, setResOk, live, flatCfg, targetPx, err, verified, exitBsBackup, boostPreset, gameBoost, appid, enable, isFlat, hadActiveFlat] {
            enableBusy_ = false;
            if (ok && appid == kBeatSaberAppId) {
                if (enable && gameBoost) {
                    pendingBsExitBackup_.clear();
                } else if (!exitBsBackup.empty()) {
                    pendingBsExitBackup_ = exitBsBackup;
                }
            }
            db_.load();
            if (!ok) {
                setStatus(StatusLine::Error, (enable ? "Enable failed: " : "Disable failed: ") + err);
                return;
            }
            if (GameInfo* game = findGame(appid)) {
                game->launchOptions = verified;
                game->launchOptionsKnown = true;
                game->enabled = launchOptionsEnabled(verified);
                if (isFlat) {
                    game->flatRes = enable ? db_.flatRes(appid, "1920x1080") : std::string("Default");
                    if (selected_ == appid) flatLive_ = flatCfg;
                } else if (enable) {
                    if (game->supportsBoostCfg) {
                        game->boostPreset = boostPreset;
                        game->gameBoost = gameBoost;
                    }
                    if (setResOk) {
                        game->hasResOverride = true;
                        int v = 0;
                        if (vr_ && vr_->connected() && vr_->getAppInt(appid, "resolutionOverride", v) && v > 0) {
                            game->targetPx = v;
                        } else {
                            game->targetPx = targetPx;
                        }
                    }
                    if (selected_ == appid) {
                        live_ = live;
                        liveFromAppFile_ = true;
                        targetPx_ = game->targetPx;
                        if (setResOk) hasResOverride_ = true;
                    }
                } else {
                    game->boostPreset = GameBoostPreset::Off;
                    game->gameBoost = false;
                    readDiskSteamVrVideo(paths_, appid, game->targetPx, game->hz, &game->hasResOverride);
                    if (vr_ && vr_->connected()) {
                        int v = 0;
                        if (vr_->getAppInt(appid, "resolutionOverride", v) && v > 0) {
                            game->targetPx = v;
                            game->hasResOverride = true;
                        }
                        if (vr_->getAppInt(appid, "preferredRefreshRate", v) && v > 0) game->hz = v;
                    }
                    if (selected_ == appid) {
                        targetPx_ = game->targetPx;
                        hz_ = game->hz;
                        hasResOverride_ = game->hasResOverride;
                    }
                }
            }
            refreshCompositorLease(nowMs_, true);
            if (isFlat) {
                setStatus(StatusLine::Ok,
                          enable ? "Theater VRS ON (Experimental) \xC2\xB7 Launch or restart game on a large virtual screen"
                                 : (hadActiveFlat
                                        ? "Theater VRS OFF \xC2\xB7 Neutralized to 1x1; exit game to unload Vulkan layer"
                                        : "Theater VRS OFF \xC2\xB7 Stock Launch Options restored"));
            } else {
                setStatus(StatusLine::Ok,
                          enable ? "Upscaler ON \xC2\xB7 Choose settings below and reload the game"
                                 : "Upscaler OFF \xC2\xB7 Stock Launch Options, SteamVR settings & game cfgs restored");
            }
        });
    });
}

void HudApp::setCpuAffinity(bool enable) {
    GameInfo* g = findGame(selected_);
    if (!g || g->runtime == GameRuntime::LeptonAndroid || enableBusy_) return;
    if (!requireUpscalerEnabled()) return;
    g->cpuAffinity = enable;
    db_.setCpuAffinity(g->appid, enable);
    db_.save(nullptr);

    if (!usesFlatTheaterBroker(g->runtime)) {
        LiveConfig c = live_;
        c.setExtra("affinity", enable ? "1" : "0");
        setLive(c, true);
    }

    HudPaths paths = paths_;
    uint32_t appid = g->appid;
    GameRuntime runtime = g->runtime;
    SfEngineProfile engProf = g->engineProfile;
    bool layerEnabled = g->enabled;
    bool fdm = g->fdm;
    bool gameBoost = g->supportsBoostCfg && g->gameBoost;
    LiveConfig liveSnap = live_;
    LaunchOptionsClient* lo = lo_;
    SteamVrBridge* vr = vr_;
    post([this, paths, appid, runtime, engProf, layerEnabled, enable, fdm, gameBoost, liveSnap, lo, vr] {
        std::string verified, loErr;
        bool updatedLo = false;
        if (layerEnabled && lo) {
            ProfilesDb db(paths.profilesJson());
            db.load();
            std::string cur;
            std::string newOpts = usesFlatTheaterBroker(runtime)
                                      ? buildLaunchOptions(paths, appid, GameRuntime::FlatTheater, enable, false, false, engProf)
                                      : buildAppLaunchOpts(paths, appid, runtime, engProf, enable, gameBoost,
                                                           fdm || db.fdm(appid, false) || readLiveConfig(paths, appid).getExtraInt("fdm", 0) != 0,
                                                           liveSnap);
            if (lo->get(appid, cur, loErr) && lo->set(appid, newOpts, verified, loErr)) {
                db.recordEnabled(appid, cur, newOpts);
                db.setCpuAffinity(appid, enable);
                db.save(nullptr);
                updatedLo = true;
            }
        }
        bool liveApplied = false;
        if (!usesFlatTheaterBroker(runtime) && layerEnabled && vr && vr->connected() && vr->activeSceneAppId() == appid) {
            uint32_t pid = vr->activeScenePid();
            if (pid > 0) liveApplied = applyProcessThreadAffinity(pid, enable);
        }
        postResult([this, appid, enable, updatedLo, verified, liveApplied] {
            db_.load();
            if (updatedLo) {
                if (GameInfo* game = findGame(appid)) {
                    game->launchOptions = verified;
                    game->launchOptionsKnown = true;
                }
            }
            setStatus(StatusLine::Ok,
                      enable ? (liveApplied ? "CPU Affinity ON \xC2\xB7 live threads pinned to Prime CPU 7 + A720"
                                            : "CPU Affinity ON \xC2\xB7 Prime CPU 7 + dedicated A720 on launch")
                             : (liveApplied ? "CPU Affinity OFF \xC2\xB7 restored default 0-7 OS scheduling"
                                            : "CPU Affinity OFF \xC2\xB7 default OS scheduling on launch"));
        });
    });
}

void HudApp::setFdm(bool enable) {
    GameInfo* g = findGame(selected_);
    if (!g || g->runtime != GameRuntime::LeptonAndroid) return;
    if (!requireUpscalerEnabled()) return;
    g->fdm = enable;
    db_.setFdm(g->appid, enable);
    db_.save(nullptr);

    LiveConfig c = live_;
    c.setExtra("fdm", enable ? "1" : "0");
    setLive(c, true);

    HudPaths paths = paths_;
    uint32_t appid = g->appid;
    GameRuntime runtime = g->runtime;
    SfEngineProfile engProf = g->engineProfile;
    bool layerEnabled = g->enabled;
    bool cpuAffinity = g->cpuAffinity;
    LiveConfig liveSnap = live_;
    LaunchOptionsClient* lo = lo_;
    post([this, paths, appid, runtime, engProf, layerEnabled, cpuAffinity, enable, liveSnap, lo] {
        std::string verified, loErr;
        bool updatedLo = false;
        ProfilesDb db(paths.profilesJson());
        db.load();
        db.setFdm(appid, enable);
        if (layerEnabled && lo) {
            std::string cur;
            std::string newOpts = buildAppLaunchOpts(paths, appid, runtime, engProf, cpuAffinity, false, enable, liveSnap);
            if (lo->get(appid, cur, loErr) && lo->set(appid, newOpts, verified, loErr)) {
                db.recordEnabled(appid, cur, newOpts);
                db.setFdm(appid, enable);
                updatedLo = true;
            }
        }
        db.save(nullptr);
        postResult([this, appid, enable, updatedLo, verified] {
            db_.load();
            if (GameInfo* game = findGame(appid)) {
                game->fdm = enable;
                if (updatedLo) {
                    game->launchOptions = verified;
                    game->launchOptionsKnown = true;
                }
            }
            setStatus(StatusLine::Ok,
                      enable ? "Hardware FDM ON \xC2\xB7 Eye-tracked Adreno FDM active on next launch"
                             : "Hardware FDM OFF \xC2\xB7 Full-rate peripheral shading on next launch");
        });
    });
}

void HudApp::setSceneVrs(int mode) {
    GameInfo* g = findGame(selected_);
    if (!g || (g->runtime != GameRuntime::OpenVrLegacy && g->runtime != GameRuntime::HostProton)) return;
    if (!requireUpscalerEnabled()) return;
    mode = std::max(0, std::min(2, mode));

    LiveConfig c = live_;
    c.setExtra("scenevrs", std::to_string(mode));
    setLive(c, true);

    HudPaths paths = paths_;
    uint32_t appid = g->appid;
    GameRuntime runtime = g->runtime;
    SfEngineProfile engProf = g->engineProfile;
    bool layerEnabled = g->enabled;
    bool cpuAffinity = g->cpuAffinity;
    bool fdm = g->fdm;
    bool gameBoost = g->supportsBoostCfg && g->gameBoost;
    LiveConfig liveSnap = live_;
    LaunchOptionsClient* lo = lo_;
    post([this, paths, appid, runtime, engProf, layerEnabled, cpuAffinity, fdm, gameBoost, mode, liveSnap, lo] {
        std::string verified, loErr;
        bool updatedLo = false;
        if (layerEnabled && lo) {
            ProfilesDb db(paths.profilesJson());
            db.load();
            std::string cur;
            std::string newOpts = buildAppLaunchOpts(paths, appid, runtime, engProf, cpuAffinity, gameBoost, fdm, liveSnap);
            if (lo->get(appid, cur, loErr) && lo->set(appid, newOpts, verified, loErr)) {
                db.recordEnabled(appid, cur, newOpts);
                db.save(nullptr);
                updatedLo = true;
            }
        }
        postResult([this, appid, mode, updatedLo, verified] {
            db_.load();
            if (updatedLo) {
                if (GameInfo* game = findGame(appid)) {
                    game->launchOptions = verified;
                    game->launchOptionsKnown = true;
                }
            }
            const char* lbl = (mode == 2) ? "Scene VRS 4x4 Perf \xC2\xB7 Eye-tracked 1x1/2x2/4x4 peripheral shading"
                            : (mode == 1) ? "Scene VRS 2x2 Bal \xC2\xB7 Eye-tracked 1x1/2x1/2x2 peripheral shading"
                                          : "Scene VRS Off \xC2\xB7 Full 1x1 scene shading";
            setStatus(StatusLine::Ok, lbl);
        });
    });
}

void HudApp::setPerfOverlay(bool enable) {
    perfOverlay_ = enable;
    db_.setPerfOverlay(enable);
    db_.save(nullptr);
    if (!enable) {
        perfPrev_ = CompositorSample{};
        perfRates_ = CompositorRates{};
        perfHistory_.clear();
    } else {
        lastPerfTickMs_ = -1e9;
    }
    setStatus(StatusLine::Ok,
              enable ? "In-Game Perf HUD ON \xC2\xB7 Bottom-center FPS, reprojection & frame-time graph active"
                     : "In-Game Perf HUD OFF");
}

bool HudApp::tickPerfOverlay(double nowMs, bool force) {
    nowMs_ = nowMs;
    if (!force && (nowMs - lastPerfTickMs_) < 500.0) return false;
    lastPerfTickMs_ = nowMs;

    hw_ = readHwTelemetry(paths_.sysfsRoot);
    uint32_t active = (vr_ && vr_->connected()) ? vr_->activeSceneAppId() : 0u;
    observeBeatSaberSceneTransition(active);
    activeAppId_ = active;
    layerTelem_ = readLayerTelemetry(paths_, active ? active : selected_);

    // Refresh active flat-game telemetry whenever no 3D VR Scene app is running
    if (active == 0u) {
        uint32_t flatId = flatSessions_.activeFlatAppId();
        FlatLayerTelemetry ft = flatId ? readFlatLayerTelemetry(paths_, flatId)
                                       : readNewestFlatLayerTelemetry(paths_, 3.5);
        if (ft.valid) flatTelem_ = ft;
        if (ft.valid && ft.ageSec < 3.5 && ft.swapW > 0u) {
            if (vr_ && vr_->connected()) {
                float hz = vr_->displayHz();
                if (hz > 1.0f) displayHz_ = hz;
            }
            PerfSample ps;
            ps.fps = static_cast<float>(ft.presentFps);
            ps.gpuMs = static_cast<float>(std::max(0.0, ft.gpuMs));
            ps.reprojPct = 0.0f;
            ps.dropped = false;
            perfHistory_.push_back(ps);
            while (perfHistory_.size() > 96) perfHistory_.pop_front();
            return true;
        }
    }

    if (vr_ && vr_->connected()) {
        float hz = vr_->displayHz();
        if (hz > 1.0f) displayHz_ = hz;
        CompositorSample s;
        if (vr_->sampleCompositor(s)) {
            s.tMs = nowMs;
            CompositorRates r = computeRates(perfPrev_, s);
            if (r.valid) {
                perfRates_ = r;
                double denom = (r.presentFps > 0.5) ? r.presentFps : std::max(r.appFps + r.reprojFps, 1.0);
                float reprojPct = static_cast<float>(std::min(100.0, std::max(0.0, 100.0 * r.reprojFps / denom)));
                PerfSample ps;
                ps.fps = static_cast<float>(r.appFps);
                ps.gpuMs = std::max(0.0f, s.gpuMs);
                ps.reprojPct = reprojPct;
                ps.dropped = (r.droppedPerSec > 0.05);
                perfHistory_.push_back(ps);
                while (perfHistory_.size() > 96) perfHistory_.pop_front();
            } else if (!perfPrev_.valid || s.pid != perfPrev_.pid) {
                perfRates_ = r;
            }
            perfPrev_ = s;
        }
    }
    return true;
}

void HudApp::setGameBoost(bool enable) {
    setGameBoostPreset(enable ? GameBoostPreset::Balanced : GameBoostPreset::Off);
}

void HudApp::setGameBoostPreset(GameBoostPreset preset) {
    GameInfo* g = findGame(selected_);
    if (!g || !g->supportsBoostCfg || enableBusy_) return;
    if (!requireUpscalerEnabled()) return;
    if (g->appid == kBeatSaberAppId && preset == GameBoostPreset::Balanced) {
        preset = GameBoostPreset::Quality;
    }
    enableBusy_ = true;
    if (g->appid == kBeatSaberAppId && preset != GameBoostPreset::Off) {
        LiveConfig c = live_;
        c.setExtra("msaa", preset == GameBoostPreset::Perf ? "1" : "2");
        setLive(c, true);
    }
    HudPaths paths = paths_;
    uint32_t appid = g->appid;
    std::string installDir = g->installDir;
    GameRuntime runtime = g->runtime;
    SfEngineProfile engProf = g->engineProfile;
    bool layerEnabled = g->enabled;
    bool cpuAffinity = g->cpuAffinity;
    bool fdm = g->fdm;
    LiveConfig liveSnap = live_;
    bool enable = (preset != GameBoostPreset::Off);
    LaunchOptionsClient* lo = lo_;
    SteamVrBridge* vr = vr_;
    post([this, paths, appid, installDir, runtime, engProf, layerEnabled, cpuAffinity, fdm, liveSnap, preset, enable, lo, vr] {
        std::string err, verified, exitBsBackup;
        if (appid == kBeatSaberAppId) {
            if (enable) {
                unlink(bsPendingExitRestorePath(paths).c_str());
            } else if (vr && vr->connected() && vr->activeSceneAppId() == appid) {
                exitBsBackup = captureBeatSaberBackupText(paths.steamRoot, installDir);
                if (!exitBsBackup.empty()) {
                    writeFileAtomic(bsPendingExitRestorePath(paths), exitBsBackup, 0644, nullptr);
                }
            }
        }
        bool ok = applyTitleBoostPreset(paths, appid, installDir, preset, &err);
        bool updatedLo = false;
        if (ok) {
            ProfilesDb db(paths.profilesJson());
            db.load();
            bool effFdm = fdm || db.fdm(appid, false) || readLiveConfig(paths, appid).getExtraInt("fdm", 0) != 0;
            db.setFdm(appid, effFdm);
            db.setCpuAffinity(appid, cpuAffinity);
            db.setGameBoostPreset(appid, preset);
            if (layerEnabled && lo) {
                std::string cur, loErr;
                std::string newOpts = buildAppLaunchOpts(paths, appid, runtime, engProf, cpuAffinity, enable, effFdm, liveSnap);
                if (lo->get(appid, cur, loErr) && lo->set(appid, newOpts, verified, loErr)) {
                    db.recordEnabled(appid, cur, newOpts);
                    db.setGameBoostPreset(appid, preset);
                    updatedLo = true;
                }
            }
            db.save(nullptr);
        }
        postResult([this, appid, preset, enable, ok, err, updatedLo, verified, exitBsBackup] {
            enableBusy_ = false;
            if (ok && appid == kBeatSaberAppId) {
                if (enable) {
                    pendingBsExitBackup_.clear();
                } else if (!exitBsBackup.empty()) {
                    pendingBsExitBackup_ = exitBsBackup;
                }
            }
            db_.load();
            if (!ok) {
                setStatus(StatusLine::Error, "Boost config failed: " + err);
                return;
            }
            if (GameInfo* game = findGame(appid)) {
                game->boostPreset = preset;
                game->gameBoost = enable;
                if (updatedLo) {
                    game->launchOptions = verified;
                    game->launchOptionsKnown = true;
                }
            }
            if (appid == kBeatSaberAppId) {
                setStatus(StatusLine::Ok,
                          enable ? strfmt("Boost %s \xC2\xB7 Beat Saber settings.ini applied (next launch)",
                                          gameBoostPresetLabel(preset))
                                 : std::string("Boost Off \xC2\xB7 stock Beat Saber settings.ini restored"));
            } else if (enable) {
                setStatus(StatusLine::Ok,
                          strfmt("Boost %s \xC2\xB7 sf_vr_boost.cfg applied (next launch / map load)",
                                 gameBoostPresetLabel(preset)));
            } else {
                setStatus(StatusLine::Ok, "Boost Off \xC2\xB7 untouched stock game cfgs restored");
            }
        });
    });
}

void HudApp::launchSelected() {
    const GameInfo* g = selectedGame();
    const bool lockActive = (launchLockAppId_ != 0 && nowMs_ < launchLockUntilMs_);
    if (!g || enableBusy_ || launchBusy_ || lockActive || g->appid == activeAppId_) return;
    flushLive();
    launchBusy_ = true;
    launchLockAppId_ = g->appid;
    launchLockUntilMs_ = nowMs_ + 10000.0;
    launchSawRunning_ = false;
    launchMinimizePending_ = false;
    setStatus(StatusLine::Info, "Launching " + g->name + "\xE2\x80\xA6");

    HudPaths paths = paths_;
    uint32_t appid = g->appid;
    std::string name = g->name;
    std::string installDir = g->installDir;
    GameRuntime runtime = g->runtime;
    bool isHybrid = g->supportsHybridFlat;
    SfEngineProfile engProf = g->engineProfile;
    bool layerEnabled = g->enabled;
    bool cpuAffinity = g->cpuAffinity;
    bool fdm = g->fdm;
    bool supportsBoost = g->supportsBoostCfg;
    GameBoostPreset boostPreset = supportsBoost ? g->boostPreset : GameBoostPreset::Off;
    bool gameBoost = (boostPreset != GameBoostPreset::Off);
    LiveConfig live = live_;
    SfFlatConfig flatSnap = flatLive_;
    if (runtime != GameRuntime::LeptonAndroid && !usesFlatTheaterBroker(runtime)) {
        live.setExtra("affinity", cpuAffinity ? "1" : "0");
    }
    LaunchOptionsClient* lo = lo_;
    SteamVrBridge* vr = vr_;

    post([this, paths, appid, name, installDir, runtime, isHybrid, engProf, layerEnabled, cpuAffinity, fdm, supportsBoost, boostPreset, gameBoost, live, flatSnap, lo, vr] {
        std::string err, verified;
        bool updatedLo = false;
        ProfilesDb db(paths.profilesJson());
        db.load();
        if (usesFlatTheaterBroker(runtime)) {
            if (layerEnabled) {
                SfFlatConfig fc = flatSnap;
                fc.enabled = true;
                if (fc.mode == SF_FLAT_MODE_OFF) {
                    fc.mode = fc.eyetrack ? SF_FLAT_MODE_THEATER_VRS : SF_FLAT_MODE_FIXED;
                }
                writeFlatLiveConfig(paths, appid, fc, nullptr);
                db.setCpuAffinity(appid, cpuAffinity);
                StageResult st = ensureLayersStaged(paths);
                if (!st.error.empty() || !st.flatVrsLayer) {
                    std::string stErr = !st.error.empty() ? st.error : (std::string("missing ") + kVkFlatVrsSoName);
                    postResult([this, stErr] {
                        launchBusy_ = false;
                        launchLockAppId_ = 0;
                        launchLockUntilMs_ = -1e9;
                        setStatus(StatusLine::Error, "Layer staging failed: " + stErr);
                    });
                    return;
                }
                if (lo) {
                    std::string cur, loErr;
                    std::string wantOpts = buildLaunchOptions(paths, appid, GameRuntime::FlatTheater, cpuAffinity, false, false, engProf);
                    if (lo->get(appid, cur, loErr) && cur != wantOpts && lo->set(appid, wantOpts, verified, loErr)) {
                        db.recordEnabled(appid, cur, wantOpts);
                        updatedLo = true;
                    }
                }
            } else if (lo) {
                std::string cur, loErr;
                if (lo->get(appid, cur, loErr) && hasAnySrlLaunchMarker(cur)) {
                    std::string orig = db.hasOrig(appid) ? db.origLaunchOptions(appid) : stripSrlLaunchOptions(cur);
                    if (hasAnySrlLaunchMarker(orig)) orig = stripSrlLaunchOptions(orig);
                    if (lo->set(appid, orig, verified, loErr)) {
                        db.recordDisabled(appid);
                        updatedLo = true;
                    }
                }
            }
        } else if (layerEnabled) {
            LiveConfig mergedLive = live;
            bool effFdm = fdm || db.fdm(appid, false) || readLiveConfig(paths, appid).getExtraInt("fdm", 0) != 0;
            if (runtime == GameRuntime::LeptonAndroid && effFdm) {
                mergedLive.setExtra("fdm", "1");
            }
            writeLiveConfigs(paths, appid, mergedLive, nullptr);
            if (supportsBoost && !applyTitleBoostPreset(paths, appid, installDir, boostPreset, &err)) {
                postResult([this, err] {
                    launchBusy_ = false;
                    launchLockAppId_ = 0;
                    launchLockUntilMs_ = -1e9;
                    setStatus(StatusLine::Error, "Pre-launch boost cfg failed: " + err);
                });
                return;
            }
            db.setCpuAffinity(appid, cpuAffinity);
            if (supportsBoost) db.setGameBoostPreset(appid, boostPreset);
            syncValveSharpeningForApp(db, appid, mergedLive);
            StageResult st = ensureLayersStaged(paths);
            if (!st.error.empty()) {
                postResult([this, st] {
                    launchBusy_ = false;
                    launchLockAppId_ = 0;
                    launchLockUntilMs_ = -1e9;
                    setStatus(StatusLine::Error, "Layer staging failed: " + st.error);
                });
                return;
            }
            if (lo) {
                std::string cur, loErr;
                std::string wantOpts = buildAppLaunchOpts(paths, appid, runtime, engProf, cpuAffinity, gameBoost, effFdm, mergedLive);
                if (lo->get(appid, cur, loErr) && cur != wantOpts && lo->set(appid, wantOpts, verified, loErr)) {
                    db.recordEnabled(appid, cur, wantOpts);
                    updatedLo = true;
                }
            }
        } else {
            if (supportsBoost || appid == kBeatSaberAppId) {
                applyTitleBoostPreset(paths, appid, installDir, GameBoostPreset::Off, nullptr);
                db.setGameBoostPreset(appid, GameBoostPreset::Off);
            }
            restoreStockVideoIfRecorded(db, appid);
            if (lo) {
                std::string cur, loErr;
                if (lo->get(appid, cur, loErr) && hasAnySrlLaunchMarker(cur)) {
                    std::string orig = db.hasOrig(appid) ? db.origLaunchOptions(appid) : stripSrlLaunchOptions(cur);
                    if (hasAnySrlLaunchMarker(orig)) orig = stripSrlLaunchOptions(orig);
                    if (lo->set(appid, orig, verified, loErr)) {
                        db.recordDisabled(appid);
                        updatedLo = true;
                    }
                }
            }
        }
        db.save(nullptr);

        bool launched = false;
        if (usesFlatTheaterBroker(runtime)) {
            if (lo) launched = lo->launchFlatGame(appid, err);
        } else if (isHybrid) {
            // Hybrid games have both Flat (often nIndex=0) and VR (nIndex>0) options; explicitly pick bIsVRLaunchOption!
            if (lo) launched = lo->launchGame(appid, err);
            if (!launched && vr && vr->connected()) launched = vr->launchApp(appid, err);
        } else {
            if (vr && vr->connected()) launched = vr->launchApp(appid, err);
            if (!launched && lo) launched = lo->launchGame(appid, err);
        }

        postResult([this, appid, name, runtime, layerEnabled, cpuAffinity, supportsBoost, boostPreset, gameBoost, launched, err, updatedLo, verified] {
            launchBusy_ = false;
            db_.load();
            if (updatedLo) {
                if (GameInfo* game = findGame(appid)) {
                    game->launchOptions = verified;
                    game->launchOptionsKnown = true;
                }
            }
            if (!launched) {
                launchLockAppId_ = 0;
                launchLockUntilMs_ = -1e9;
                launchMinimizePending_ = false;
                setStatus(StatusLine::Error, "Launch failed: " + (err.empty() ? std::string("SteamVR/Steam unavailable") : err));
                return;
            }
            noteAppLaunched(appid);
            launchLockAppId_ = appid;
            launchLockUntilMs_ = nowMs_ + 10000.0;
            launchSawRunning_ = false;
            launchMinimizePending_ = true;
            launchMinimizeAppId_ = appid;
            launchMinimizeFlat_ = usesFlatTheaterBroker(runtime);
            launchMinimizeAtMs_ = nowMs_ + 2000.0;
            if (layerEnabled && runtime != GameRuntime::LeptonAndroid) {
                affinityTrackAppId_ = appid;
                affinityTrackStartMs_ = nowMs_;
                affinityTrackNextMs_ = nowMs_ + 1500.0;
            }
            std::string note = (layerEnabled && runtime != GameRuntime::LeptonAndroid)
                                   ? (cpuAffinity ? " \xC2\xB7 Affinity ON" : " \xC2\xB7 Affinity OFF")
                                   : "";
            if (supportsBoost) {
                note += gameBoost ? (std::string(" \xC2\xB7 Boost ") + gameBoostPresetLabel(boostPreset))
                                  : std::string(" \xC2\xB7 Boost Off");
            }
            setStatus(StatusLine::Ok, "Launched " + name + note);
        });
    });
}

const LiveConfig& HudApp::activeSceneLiveCached(uint32_t activeAppId, double nowMs) {
    if (!activeAppId) return live_;
    if (selected_ == activeAppId && liveDirty_) {
        bgCacheAppId_ = activeAppId;
        bgCacheLive_ = live_;
        return bgCacheLive_;
    }
    if (bgCacheAppId_ != activeAppId || (nowMs - bgCacheLastStatMs_) >= 200.0) {
        bgCacheLastStatMs_ = nowMs;
        struct stat st = {};
        uint64_t mtimeNs = 0;
        if (stat(paths_.liveHost(activeAppId).c_str(), &st) == 0) {
            mtimeNs = static_cast<uint64_t>(st.st_mtim.tv_sec) * 1000000000ULL +
                      static_cast<uint64_t>(st.st_mtim.tv_nsec);
        }
        if (bgCacheAppId_ != activeAppId || mtimeNs != bgCacheMtimeNs_) {
            bgCacheAppId_ = activeAppId;
            bgCacheMtimeNs_ = mtimeNs;
            bgCacheLive_ = readLiveConfig(paths_, activeAppId);
            if (selected_ == activeAppId && !liveDirty_) {
                live_ = bgCacheLive_;
            }
        }
    }
    return bgCacheLive_;
}

void HudApp::refreshCompositorLease(double nowMs, bool force) {
    if (!vr_ || !vr_->connected()) {
        if (leasePublishedActive_) {
            revokeCompositorLease(paths_);
            leasePublishedActive_ = false;
        }
        return;
    }
    // Read live active scene WITHOUT mutating activeAppId_ (refreshTelemetry owns activeAppId_ transitions!)
    uint32_t active = vr_->activeSceneAppId();
    uint32_t pid = vr_->activeScenePid();

    bool wantActive = false;
    LiveConfig lc;
    if (active != 0) {
        const GameInfo* g = findGame(active);
        bool isEnabled = g ? (g->enabled && usesCompositorLease(g->runtime))
                           : launchOptionsEnabled(db_.lastKnownLaunchOptions(active));
        if (isEnabled) {
            lc = activeSceneLiveCached(active, nowMs);
            wantActive = (lc.getExtraInt("compfuse", 0) != 0) && (lc.mode != "off");
        }
    }

    if (!wantActive) {
        if (leasePublishedActive_ || (force && fileExists(paths_.compositorLeaseHost()))) {
            revokeCompositorLease(paths_);
            leasePublishedActive_ = false;
            lastLeaseWriteMs_ = nowMs;
        }
        return;
    }

    std::string algoExtra = lc.getExtraStr("compalgo");
    uint8_t compAlgo = (lc.mode == "crisp" || lc.mode == "crisp_split" || algoExtra == "crisp")
                           ? SF_COMP_ALGO_CRISP
                           : SF_COMP_ALGO_CALM;
    if (!force && leasePublishedActive_ && lastLeaseAlgo_ == compAlgo && (nowMs - lastLeaseWriteMs_) < 450.0) {
        return;
    }
    lastLeaseWriteMs_ = nowMs;
    lastLeaseAlgo_ = compAlgo;
    leasePublishedActive_ = writeCompositorLease(
        paths_, active, pid, true, lc.mode == "passthru",
        lc.getExtraInt("fxaa", 1) != 0, (lc.hud != 0) && (lc.mode == "passthru"), lc.sharpness,
        kSfCompositorLeaseDefaultTtlNs, compAlgo);
}

void HudApp::refreshGazeBroker(double nowMs) {
    if (!vr_ || !vr_->connected()) {
        fastGazeNeeded_ = false;
        return;
    }
    // Read live active scene WITHOUT mutating activeAppId_ (refreshTelemetry owns activeAppId_ transitions!)
    uint32_t active = vr_->activeSceneAppId();
    if (!active) {
        fastGazeNeeded_ = false;
        return;
    }
    const GameInfo* g = findGame(active);
    bool isVrGazeEnabled = false;
    if (g) {
        isVrGazeEnabled = g->enabled && usesOpenXrGazeBroker(g->runtime);
    } else {
        // Support immediate trusted gaze broker even before the user opens the dashboard for the first time!
        std::string lo = db_.lastKnownLaunchOptions(active);
        isVrGazeEnabled = (lo.find("SF_VR_ENABLE_OPENXR=1") != std::string::npos ||
                           lo.find("LEPTON_ENV_SF_VR_ENABLE_OPENXR=1") != std::string::npos ||
                           lo.find("SF_VR_ENABLE_OPENVR=1") != std::string::npos);
    }
    if (!isVrGazeEnabled) {
        fastGazeNeeded_ = false;
        return;
    }
    const LiveConfig& lc = activeSceneLiveCached(active, nowMs);
    if (lc.getExtraInt("eyetrack", 0) != 1) {
        fastGazeNeeded_ = false;
        return;
    }

    fastGazeNeeded_ = true;
    if ((nowMs - lastGazeBrokerMs_) < 3.5) return;

    TrustedGazeObservation obs{};
    vr_->sampleTrustedEyeGaze(obs);
    const bool newExposure = (obs.sampleMonoNs != 0ULL && obs.sampleMonoNs != lastBrokerSampleNs_);
    const bool stateChanged = (obs.valid != lastBrokerValid_);
    if (!newExposure && !stateChanged && (nowMs - lastGazeBrokerMs_) < 18.0) {
        return; // Avoid redundant disk writes between sensor exposures while keeping <20 ms heartbeat
    }
    lastGazeBrokerMs_ = nowMs;
    lastBrokerSampleNs_ = obs.sampleMonoNs;
    lastBrokerValid_ = obs.valid;
    gazeBrokerSeq_ += 2u;
    writeTrustedGazeBrokerPacket(paths_, gazeBrokerSeq_, obs);
}

void HudApp::observeBeatSaberSceneTransition(uint32_t active) {
    const bool nowBs = (active == kBeatSaberAppId);
    if (nowBs) {
        beatSaberSceneActive_ = true;
        return;
    }
    if (!beatSaberSceneActive_) return;
    beatSaberSceneActive_ = false;

    const GameInfo* bs = findGame(kBeatSaberAppId);
    std::string bsInstall = bs ? bs->installDir : std::string();
    std::string exitBackup = pendingBsExitBackup_;
    pendingBsExitBackup_.clear();
    HudPaths paths = paths_;
    post([paths, bsInstall, exitBackup] {
        usleep(600000);  // allow Beat Saber OnApplicationQuit settings.ini flush to settle
        ProfilesDb exitDb(paths.profilesJson());
        exitDb.load();
        const bool diskEnabled = launchOptionsEnabled(exitDb.lastKnownLaunchOptions(kBeatSaberAppId));
        const GameBoostPreset diskBoost = diskEnabled
                                              ? exitDb.gameBoostPreset(kBeatSaberAppId, GameBoostPreset::Off)
                                              : GameBoostPreset::Off;
        std::string pendPath = bsPendingExitRestorePath(paths);
        std::string effBackup = exitBackup;
        if (effBackup.empty() && isFile(pendPath)) {
            readFile(pendPath, effBackup);
        }
        if (diskEnabled && diskBoost != GameBoostPreset::Off) {
            if (!effBackup.empty()) {
                std::string iniPath = findBeatSaberSettingsIni(paths.steamRoot, bsInstall);
                if (!iniPath.empty() && !isFile(iniPath + ".srl_backup")) {
                    writeFileAtomic(iniPath + ".srl_backup", effBackup, 0644, nullptr);
                }
            }
            unlink(pendPath.c_str());
            applyBeatSaberBoostPreset(paths.steamRoot, bsInstall, diskBoost, nullptr);
        } else if (!effBackup.empty()) {
            restoreBeatSaberFromBackupText(paths.steamRoot, bsInstall, effBackup);
            unlink(pendPath.c_str());
        }
    });
}

void HudApp::onSceneChanged(double nowMs) {
    nowMs_ = nowMs;
    if (!vr_ || !vr_->connected()) return;
    uint32_t active = vr_->activeSceneAppId();
    observeBeatSaberSceneTransition(active);
    activeAppId_ = active;
    refreshCompositorLease(nowMs, true);
    if (!active) {
        affinityTrackAppId_ = 0;
        return;
    }
    noteAppLaunched(active);
    const GameInfo* g = findGame(active);
    // CRITICAL ISOLATION: NEVER modify OS thread CPU affinity for disabled, unconfigured, or flat games!
    if (g && g->enabled && g->runtime != GameRuntime::LeptonAndroid && !usesFlatTheaterBroker(g->runtime)) {
        affinityTrackAppId_ = active;
        affinityTrackStartMs_ = nowMs;
        affinityTrackNextMs_ = nowMs + 1000.0;
    } else {
        affinityTrackAppId_ = 0;
    }
}

void HudApp::pollBackgroundAffinity(double nowMs) {
    nowMs_ = nowMs;
    drainResults();
    refreshCompositorLease(nowMs, false);
    refreshGazeBroker(nowMs);
    flatSessions_.tick(nowMs, paths_, db_, vr_);
    uint32_t curFlat = flatSessions_.activeFlatAppId();
    if (curFlat != lastNotedFlatAppId_) {
        lastNotedFlatAppId_ = curFlat;
        if (curFlat != 0u) noteAppLaunched(curFlat);
    }
    tickBugReport(nowMs);
    if (!affinityTrackAppId_ || !vr_ || !vr_->connected()) return;
    if (nowMs - affinityTrackStartMs_ > 22000.0) {
        affinityTrackAppId_ = 0;
        return;
    }
    if (nowMs < affinityTrackNextMs_) return;
    affinityTrackNextMs_ = nowMs + 3500.0;
    uint32_t active = vr_->activeSceneAppId();
    uint32_t pid = vr_->activeScenePid();
    if (active == affinityTrackAppId_ && pid > 0) {
        const GameInfo* g = findGame(active);
        bool isEnabled = g ? g->enabled : launchOptionsEnabled(db_.lastKnownLaunchOptions(active));
        if (!isEnabled) {
            affinityTrackAppId_ = 0;
            return;
        }
        bool want = g ? g->cpuAffinity : db_.cpuAffinity(active, true);
        applyProcessThreadAffinity(pid, want);
    }
}

int HudApp::matchingPreset() const {
    const GameInfo* g = selectedGame();
    if (g && !g->enabled) return -1;
    std::vector<const Preset*> presets = curatedPresetsForApp(selected_);
    if (presets.empty()) return -1;
    for (size_t i = 0; i < presets.size(); ++i) {
        const Preset& p = *presets[i];
        if (live_.mode != p.mode || live_.roi != p.roi || live_.hud != p.hud || live_.renderPx != p.renderPx ||
            std::fabs(live_.sharpness - p.sharpness) >= 0.005 || targetPx_ != p.targetPx || hz_ != p.hz) {
            continue;
        }
        if (p.compfuse >= 0 && live_.getExtraInt("compfuse", 0) != p.compfuse) continue;
        if (p.compalgo && p.compalgo[0] && p.compfuse > 0 &&
            live_.getExtraStr("compalgo", "calm") != p.compalgo) continue;
        if (p.scenevrs >= 0 && live_.getExtraInt("scenevrs", 0) != p.scenevrs) continue;
        if (p.msaa >= 0 && live_.getExtraInt("msaa", 1) != p.msaa) continue;
        if (p.fdm >= 0) {
            int curFdm = live_.getExtraInt("fdm", (g && g->fdm) ? 1 : 0);
            if ((curFdm != 0 ? 1 : 0) != p.fdm) continue;
        }
        if (p.hasBoostPreset && g && g->supportsBoostCfg && g->boostPreset != p.boostPreset) continue;
        return static_cast<int>(i);
    }
    return -1;
}

int HudApp::matchingFlatPreset() const {
    const GameInfo* g = selectedGame();
    if (!g || !usesFlatTheaterBroker(g->runtime) || !g->enabled) return -1;
    std::vector<const FlatPreset*> presets = curatedFlatPresetsForApp(selected_);
    if (presets.empty()) return -1;
    std::string curRes = g->flatRes.empty() ? std::string("1920x1080") : g->flatRes;
    for (size_t i = 0; i < presets.size(); ++i) {
        const FlatPreset& p = *presets[i];
        if (curRes != p.flatRes) continue;
        if (flatLive_.mode != p.mode || flatLive_.eyetrack != p.eyetrack ||
            std::fabs(flatLive_.foveaDeg - p.foveaDeg) >= 0.05f ||
            flatLive_.maxFragment != p.maxFragment ||
            flatLive_.fpsLimit != p.fpsLimit ||
            flatLive_.upscale != p.upscale ||
            flatLive_.sharpTier != p.sharpTier ||
            flatLive_.upscaleFxaa != p.upscaleFxaa) {
            continue;
        }
        if (p.affinity >= 0 && g->cpuAffinity != (p.affinity != 0)) continue;
        return static_cast<int>(i);
    }
    return -1;
}

void HudApp::onTheaterReset() {
    if (vr_) vr_->invalidateTheaterCalibration();
    flatSessions_.resetTrackingState();
}

void HudApp::onShown(double nowMs) {
    nowMs_ = nowMs;
    if (!discoveredOnce_ && !discovering_) refreshGames();
    onTheaterReset();
    lastTelemetryMs_ = -1e9;
}

void HudApp::refreshTelemetry(double nowMs) {
    lastTelemetryMs_ = nowMs;
    hw_ = readHwTelemetry(paths_.sysfsRoot);
    if (vr_ && vr_->connected()) {
        uint32_t active = vr_->activeSceneAppId();
        if (active != activeAppId_) {
            onSceneChanged(nowMs);
            if (active && active != lastAutoSelected_ && findGame(active)) {
                lastAutoSelected_ = active;
                selectApp(active);
            }
        }
        CompositorSample s;
        if (vr_->sampleCompositor(s)) {
            s.tMs = nowMs;
            if (!compPrev_.valid || s.pid != compPrev_.pid || nowMs - compPrev_.tMs >= 1000.0) {
                CompositorRates r = computeRates(compPrev_, s);
                if (r.valid || !compPrev_.valid || s.pid != compPrev_.pid) rates_ = r;
                compPrev_ = s;
            }
            rates_.gpuMs = s.gpuMs;
        }
        displayHz_ = vr_->displayHz();
    }
    layerTelem_ = readLayerTelemetry(paths_, activeAppId_ ? activeAppId_ : selected_);
    uint32_t flatId = flatSessions_.activeFlatAppId() ? flatSessions_.activeFlatAppId() : selected_;
    if (flatId != 0u) {
        flatTelem_ = readFlatLayerTelemetry(paths_, flatId);
    }
}

bool HudApp::tick(double nowMs, bool visible) {
    nowMs_ = nowMs;
    bool dirty = false;
    {
        std::lock_guard<std::mutex> lk(resultsMu_);
        dirty = !results_.empty();
    }
    drainResults();
    pollBackgroundAffinity(nowMs);
    if (liveDirty_ && nowMs - lastLiveWriteMs_ >= 120.0) {
        writeLiveNow();
        dirty = true;
    }
    if (visible && nowMs - lastTelemetryMs_ >= 500.0) {
        refreshTelemetry(nowMs);
        dirty = true;
    }
    if (launchLockAppId_ != 0) {
        bool lockRunning = (activeAppId_ == launchLockAppId_) ||
                           (flatSessions_.activeFlatAppId() == launchLockAppId_);
        if (lockRunning) {
            launchSawRunning_ = true;
        } else if (launchSawRunning_ || nowMs >= launchLockUntilMs_) {
            launchLockAppId_ = 0;
            launchLockUntilMs_ = -1e9;
            launchSawRunning_ = false;
            dirty = true;
        }
    }
    if (launchMinimizePending_ && nowMs >= launchMinimizeAtMs_) {
        launchMinimizePending_ = false;
        if (visible) {
            if (vr_) vr_->hideDashboardOverlay();
            if (lo_) {
                LaunchOptionsClient* lo = lo_;
                uint32_t minAppId = launchMinimizeAppId_;
                bool isFlat = launchMinimizeFlat_;
                post([lo, minAppId, isFlat] {
                    std::string ignored;
                    lo->minimizeDashboard(minAppId, isFlat, ignored);
                });
            }
            dirty = true;
        }
    }
    double age = nowMs - status_.atMs;
    if (age >= 6000.0 && age < 6000.0 + 600.0) dirty = true;  // toast fade-out frames
    return dirty;
}

// ---------------------------------------------------------------------------------------------
// Widgets

namespace {
bool isPerGameSettingWidget(const std::string& id) {
    if (startsWith(id, "live.")) return id != "live.advanced";
    if (startsWith(id, "next.")) return true;
    if (startsWith(id, "flat.")) return true;
    if (startsWith(id, "game.")) {
        return id != "game.enable" && id != "game.enable.info" && id != "game.launch" &&
               id != "game.hybridmode" && id != "game.fav";
    }
    return false;
}
}  // namespace

int HudApp::segmented(Ui& ui, const std::string& id, const Rect& r, const std::vector<std::string>& labels, int selected,
                      bool enabled, uint32_t disabledMask) {
    const Theme& t = ui.theme;
    bool lockedOff = isPerGameSettingWidget(id) && isSelectedUpscalerOff();
    bool visEnabled = enabled && !lockedOff;
    float rad = std::min(14.0f, r.h * 0.5f);
    ui.dl.rrect(r, rad, t.well);
    ui.dl.stroke(r, rad, 1, t.stroke);
    const float pad = 4;
    int n = static_cast<int>(labels.size());
    float cw = (r.w - 2 * pad) / static_cast<float>(n);
    if (selected >= 0) {
        float tx = r.x + pad + cw * static_cast<float>(selected);
        float x = ui.anim(id + "#sel", tx, 22.0f);
        Rect s{x, r.y + pad, cw, r.h - 2 * pad};
        ui.dl.shadow(Rect{s.x, s.y + 2, s.w, s.h}, rad - 3, 6, rgb(0x000000, 0.35f));
        ui.dl.rrect(s, rad - 3, visEnabled ? t.accentHi : t.strokeHi, visEnabled ? t.accent : t.stroke);
    }
    int clicked = -1;
    for (int i = 0; i < n; ++i) {
        bool maskAllowed = ((disabledMask & (1u << static_cast<uint32_t>(i))) == 0u);
        bool hitEnabled = enabled && maskAllowed;
        bool itemVisEnabled = visEnabled && maskAllowed;
        Rect c{r.x + pad + cw * static_cast<float>(i), r.y + pad, cw, r.h - 2 * pad};
        Ui::Hit h = ui.interact(id + "." + std::to_string(i), c, hitEnabled);
        float hv = ui.anim(id + "." + std::to_string(i) + "#hover", h.hovered && i != selected ? 1.0f : 0.0f);
        if (hv > 0.01f) ui.dl.rrect(c, rad - 3, rgb(0xFFFFFF, 0.07f * hv));
        if (i > 0 && i != selected && i - 1 != selected)
            ui.dl.rrect(Rect{c.x - 0.5f, c.y + 11, 1, c.h - 22}, 0.5f, withAlpha(t.stroke, 0.8f));
        Color tc = (i == selected && visEnabled) ? rgb(0xFFFFFF) : (itemVisEnabled ? t.text : t.faint);
        ui.dl.textIn(ui.font, c.inset(4), kBody, tc, labels[static_cast<size_t>(i)], Align::Center, i == selected ? 0.35f : 0.1f);
        if (h.clicked) {
            if (lockedOff) {
                requireUpscalerEnabled();
            } else if (i != selected) {
                clicked = i;
            }
        }
    }
    return clicked;
}

bool HudApp::toggle(Ui& ui, const std::string& id, const Rect& r, bool on, bool enabled) {
    const Theme& t = ui.theme;
    bool lockedOff = isPerGameSettingWidget(id) && isSelectedUpscalerOff();
    bool visEnabled = enabled && !lockedOff;
    Ui::Hit h = ui.interact(id, r, enabled);
    float k = ui.anim(id + "#on", (on && visEnabled) ? 1.0f : 0.0f, 18.0f);
    Color track = lerp(t.well, t.accent, k);
    if (!visEnabled) track = lerp(track, t.well, 0.6f);
    ui.dl.rrect(r, r.h * 0.5f, track);
    ui.dl.stroke(r, r.h * 0.5f, 1, lerp(t.strokeHi, t.accentHi, k));
    float kr = r.h * 0.5f - 4;
    float kx = r.x + 4 + kr + (r.w - 8 - 2 * kr) * k;
    ui.dl.shadow(Rect{kx - kr, r.cy() - kr + 1.5f, kr * 2, kr * 2}, kr, 3, rgb(0x000000, 0.45f));
    ui.dl.circle(kx, r.cy(), kr + (h.hovered ? 1.5f : 0.0f), visEnabled ? rgb(0xFFFFFF) : t.dim);
    if (h.clicked && lockedOff) {
        requireUpscalerEnabled();
        return false;
    }
    return h.clicked;
}

bool HudApp::slider(Ui& ui, const std::string& id, const Rect& r, double& value, double lo, double hi, double step,
                    bool enabled, bool& released) {
    const Theme& t = ui.theme;
    bool lockedOff = isPerGameSettingWidget(id) && isSelectedUpscalerOff();
    bool visEnabled = enabled && !lockedOff;
    released = false;
    Rect track{r.x + 14, r.cy() - 4, r.w - 28, 8};
    Ui::Hit h = ui.interact(id, r, enabled, /*captureDrag=*/!lockedOff);
    bool changed = false;
    if (lockedOff) {
        if (h.clicked || (h.hovered && ui.input().pressed)) {
            requireUpscalerEnabled();
        }
    } else {
        if (h.held) {
            double f = std::max(0.0, std::min(1.0, static_cast<double>((ui.input().x - track.x) / std::max(1.0f, track.w))));
            double v = lo + f * (hi - lo);
            v = std::round(v / step) * step;
            v = std::max(lo, std::min(hi, v));
            if (std::fabs(v - value) > step * 0.25) {
                value = v;
                changed = true;
            }
        }
        if (ui.isActive(id) && ui.input().released) released = true;
    }
    double f = (value - lo) / (hi - lo);
    float fx = track.x + static_cast<float>(f) * track.w;
    ui.dl.rrect(track, 4, t.well);
    ui.dl.stroke(track, 4, 1, t.stroke);
    ui.dl.rrect(Rect{track.x, track.y, fx - track.x, track.h}, 4, visEnabled ? t.accentHi : t.strokeHi,
                visEnabled ? t.accent : t.stroke);
    float grow = ui.anim(id + "#knob", (visEnabled && (h.hovered || h.held)) ? 1.0f : 0.0f);
    float kr = 13 + 3 * grow;
    if (visEnabled && h.held) ui.dl.circle(fx, r.cy(), kr + 10, withAlpha(t.accent, 0.18f));
    ui.dl.shadow(Rect{fx - kr, r.cy() - kr + 2, kr * 2, kr * 2}, kr, 4, rgb(0x000000, 0.5f));
    ui.dl.circle(fx, r.cy(), kr, visEnabled ? rgb(0xFFFFFF) : t.dim);
    ui.dl.circle(fx, r.cy(), kr - 5, visEnabled ? t.accent : t.strokeHi);
    return changed;
}

bool HudApp::button(Ui& ui, const std::string& id, const Rect& r, const std::string& label, bool primary, bool enabled,
                    bool spinning) {
    const Theme& t = ui.theme;
    Ui::Hit h = ui.interact(id, r, enabled && !spinning);
    float hv = ui.anim(id + "#hover", h.hovered ? 1.0f : 0.0f);
    Color top = spinning ? lerp(t.panelHi, t.accentDeep, 0.70f) : (primary ? t.accentHi : t.panelHi);
    Color bot = spinning ? lerp(t.panel, t.accentDeep, 0.80f) : (primary ? t.accent : t.panel);
    if (h.held) std::swap(top, bot);
    ui.dl.rrect(r, 12, lerp(top, rgb(0xFFFFFF), 0.08f * hv), lerp(bot, rgb(0xFFFFFF), 0.06f * hv));
    ui.dl.stroke(r, 12, 1, (primary || spinning) ? withAlpha(t.accentHi, 0.68f) : t.strokeHi);
    if (spinning) {
        const float rad = 7.4f;
        const float gap = 8.0f;
        float tw = std::min(r.w - 34.0f, ui.font.measure(label, kBody));
        float totalW = rad * 2.0f + gap + tw;
        float startX = r.cx() - totalW * 0.5f;
        float scx = startX + rad;
        float scy = r.cy();
        float spin = static_cast<float>(std::fmod(nowMs_ * 0.0075, 6.2831853));
        ui.dl.arc(scx, scy, rad, 2.1f, 0.0f, 6.2831853f, withAlpha(t.accentHi, 0.22f));
        ui.dl.arc(scx, scy, rad, 2.4f, spin, spin + 4.35f, t.accentHi);
        ui.dl.textIn(ui.font, Rect{startX + rad * 2.0f + gap, r.y, r.right() - (startX + rad * 2.0f + gap) - 6.0f, r.h},
                     kBody, t.text, label, Align::Left, 0.2f);
        ui.requestFrame();
    } else {
        ui.dl.textIn(ui.font, r, kBody, enabled ? t.text : t.faint, label, Align::Center, 0.2f);
    }
    return h.clicked;
}

void HudApp::card(Ui& ui, const Rect& r, const std::string& title, const std::string& hint) {
    const Theme& t = ui.theme;
    ui.dl.shadow(Rect{r.x, r.y + 6, r.w, r.h}, 20, 18, rgb(0x000000, 0.35f));
    ui.dl.rrect(r, 20, t.panelHi, t.panel);
    ui.dl.stroke(r, 20, 1, withAlpha(t.strokeHi, 0.7f));
    if (!title.empty()) ui.dl.textIn(ui.font, Rect{r.x + 22, r.y + 14, r.w * 0.6f, 22}, kCaps, t.dim, title, Align::Left, 0.35f);
    if (!hint.empty())
        ui.dl.textIn(ui.font, Rect{r.x + r.w * 0.45f, r.y + 14, r.w * 0.55f - 22, 22}, kCaps, t.faint, hint, Align::Right);
}

void HudApp::rowLabel(Ui& ui, const Rect& r, const std::string& text) {
    ui.dl.textIn(ui.font, r, kBody, ui.theme.dim, text, Align::Left, 0.15f);
}

void HudApp::rowLabelInfo(Ui& ui, const std::string& id, const Rect& r, const std::string& text,
                          const std::string& tipTitle, const std::string& tipBody) {
    const Theme& t = ui.theme;
    float maxTextW = std::max(24.0f, r.w - 30.0f);
    float tw = std::min(maxTextW, ui.font.measure(text, kBody));
    Rect textRect{r.x, r.y, maxTextW, r.h};
    Rect info{r.x + tw + 6.0f, r.cy() - 10.5f, 21.0f, 21.0f};
    Ui::Hit ih = ui.interact(id, Rect{r.x, r.y + 4.0f, std::min(r.w - 2.0f, tw + 30.0f), r.h - 8.0f});
    ui.dl.textIn(ui.font, textRect, kBody, ui.theme.dim, text, Align::Left, 0.15f);
    ui.dl.circle(info.cx(), info.cy(), 10.5f, ih.hovered ? t.accent : t.well);
    ui.dl.stroke(info, 11.0f, 1.4f, ih.hovered ? t.accentHi : t.strokeHi);
    ui.dl.textIn(ui.font, info, 14.0f, ih.hovered ? rgb(0xFFFFFF) : t.dim, "i", Align::Center, 0.5f);
    if (ih.hovered) {
        tooltip_.show = true;
        tooltip_.anchor = r;
        tooltip_.title = tipTitle;
        tooltip_.text = tipBody;
    }
}

void HudApp::rightLabelInfo(Ui& ui, const std::string& id, const Rect& r, const std::string& text, Color col,
                            const std::string& tipTitle, const std::string& tipBody) {
    const Theme& t = ui.theme;
    float tw = ui.font.measure(text, kBody);
    Rect info{r.right() - tw - 30.0f, r.cy() - 11.0f, 22.0f, 22.0f};
    Ui::Hit ih = ui.interact(id, Rect{info.x - 4.0f, r.y + 4.0f, tw + 36.0f, r.h - 8.0f});
    ui.dl.textIn(ui.font, r, kBody, col, text, Align::Right, 0.15f);
    ui.dl.circle(info.cx(), info.cy(), 10.5f, ih.hovered ? t.accent : t.well);
    ui.dl.stroke(info, 11.0f, 1.4f, ih.hovered ? t.accentHi : t.strokeHi);
    ui.dl.textIn(ui.font, info, 14.0f, ih.hovered ? rgb(0xFFFFFF) : t.dim, "i", Align::Center, 0.5f);
    if (ih.hovered) {
        tooltip_.show = true;
        tooltip_.anchor = Rect{info.x, r.y, tw + 32.0f, r.h};
        tooltip_.title = tipTitle;
        tooltip_.text = tipBody;
    }
}

// ---------------------------------------------------------------------------------------------
// Layout

namespace {

void drawSrlFoveaMark(DrawList& dl, const Rect& g) {
    const Color white = rgb(0xFFFFFF);
    const Color steamBlue = rgb(0x1A9FFF);
    const float arm = g.w * 0.64f;
    const float th = g.w * 0.19f;
    // Upper-left Steam Frame bracket (┌)
    dl.rrect(Rect{g.x, g.y, arm, th}, 0.0f, white);
    dl.rrect(Rect{g.x, g.y, th, arm}, 0.0f, white);
    // Lower-right opposing bracket (┘)
    dl.rrect(Rect{g.right() - arm, g.bottom() - th, arm, th}, 0.0f, white);
    dl.rrect(Rect{g.right() - th, g.bottom() - arm, th, arm}, 0.0f, white);
    // Centered eye-tracked pupil
    dl.circle(g.cx(), g.cy(), g.w * 0.205f, steamBlue);
}

}  // namespace

void HudApp::drawIcon(DrawList& dl, const FontAtlas& font, float size) const {
    (void)font;
    const Theme t;
    float s = size / 256.0f;
    Rect bg{8 * s, 8 * s, 240 * s, 240 * s};
    dl.shadow(Rect{bg.x, bg.y + 4 * s, bg.w, bg.h}, 54 * s, 8 * s, rgb(0x000000, 0.55f));
    dl.rrect(bg, 54 * s, rgb(0x05070A), rgb(0x000000));
    dl.stroke(bg, 54 * s, 2.5f * s, withAlpha(t.strokeHi, 0.75f));
    float pad = 54 * s;
    drawSrlFoveaMark(dl, Rect{pad, pad, size - 2.0f * pad, size - 2.0f * pad});
}

void HudApp::drawBackground(Ui& ui) {
    const Theme& t = ui.theme;
    float W = ui.dl.width(), H = ui.dl.height();
    ui.dl.rrect(Rect{0, 0, W, H}, 0, t.bg1, t.bg0);
    ui.dl.shadow(Rect{-160, -220, 620, 420}, 210, 160, withAlpha(t.accent, 0.10f));
    ui.dl.shadow(Rect{W - 420, H - 160, 560, 360}, 180, 160, withAlpha(t.npu, 0.05f));
}

void HudApp::drawPerfOverlay(DrawList& dl, const FontAtlas& font, float width, float height) const {
    const Theme t;
    const float s = height / 128.0f;  // Scales cleanly from 680x128 base -> 816x154 (+20%)
    Rect pill{4.0f * s, 4.0f * s, width - 8.0f * s, height - 8.0f * s};

    const bool flatActive = (activeAppId_ == 0u) && flatTelem_.valid && flatTelem_.ageSec < 3.5 && flatTelem_.swapW > 0u;
    double hzRef = displayHz_ > 1.0f ? static_cast<double>(displayHz_) : 90.0;
    if (flatActive) {
        if (flatTelem_.fpsLimit >= 15u) {
            hzRef = static_cast<double>(flatTelem_.fpsLimit);
        } else if (flatTelem_.presentFps > 1.0) {
            // Snap flat frame-time graph reference to nearest standard game cap (60 / 90 / 120 Hz)
            hzRef = (flatTelem_.presentFps < 70.0) ? 60.0 : (flatTelem_.presentFps < 102.0 ? 90.0 : 120.0);
        }
    }
    double budgetMs = 1000.0 / hzRef;
    const CompositorRates& rt = perfRates_.valid ? perfRates_ : rates_;
    double appFps = flatActive ? flatTelem_.presentFps
                               : (rt.valid ? rt.appFps : (layerTelem_.valid && layerTelem_.ageSec < 5.0 ? layerTelem_.fps : NAN));
    double reprojPct = NAN;
    if (!flatActive && rt.valid) {
        double denom = (rt.presentFps > 0.5) ? rt.presentFps : std::max(rt.appFps + rt.reprojFps, 1.0);
        reprojPct = std::min(100.0, std::max(0.0, 100.0 * rt.reprojFps / denom));
    }
    double gpuMs = flatActive ? (flatTelem_.gpuMs > 0.01 ? flatTelem_.gpuMs : NAN)
                              : (rt.valid && rt.gpuMs > 0.0 ? rt.gpuMs : NAN);
    bool hasDrops = !flatActive && rt.valid && rt.droppedPerSec > 0.05;
    bool hasReproj = !flatActive && std::isfinite(reprojPct) && reprojPct >= 1.0;
    bool flatNoEye = flatActive && (flatTelem_.reason == "gaze_unavailable_coarse" ||
                                    flatTelem_.reason == "gaze_unavailable_1x1");

    Color statusCol = hasDrops ? t.bad : ((hasReproj || flatNoEye) ? t.warn : (std::isfinite(appFps) ? t.good : t.accentHi));

    dl.rrect(pill, 22.0f * s, rgb(0x0B1118, 0.90f), rgb(0x060A0F, 0.92f));
    dl.stroke(pill, 22.0f * s, 1.5f * s, withAlpha(statusCol, 0.65f));

    // Left panel: Fovea mini-mark + Big FPS + Reproj % / VRS coverage + GPU ms + Power/Temp summary
    Rect markBox{pill.x + 16.0f * s, pill.y + 16.0f * s, 22.0f * s, 22.0f * s};
    drawSrlFoveaMark(dl, markBox);

    std::string fpsVal = std::isfinite(appFps) ? strfmt("%.0f", appFps) : std::string("\xE2\x80\x94");
    Color fpsCol = hasDrops ? t.bad : (hasReproj ? t.warn : (std::isfinite(appFps) ? t.good : t.text));
    dl.textIn(font, Rect{pill.x + 46.0f * s, pill.y + 8.0f * s, 88.0f * s, 40.0f * s}, 34.0f * s, fpsCol, fpsVal, Align::Left, 0.6f);
    float fpsW = std::min(84.0f * s, font.measure(fpsVal, 34.0f * s));
    dl.textIn(font, Rect{pill.x + 48.0f * s + fpsW, pill.y + 20.0f * s, 44.0f * s, 24.0f * s}, 15.0f * s, t.dim, "FPS", Align::Left, 0.3f);

    std::string repStr;
    Color repCol = t.dim;
    if (flatActive) {
        if (flatTelem_.mode == "observe") {
            repStr = "OBSERVE";
            repCol = t.accentHi;
        } else if (flatNoEye) {
            repStr = "0% NO EYE";
            repCol = t.warn;
        } else if (flatTelem_.selectedInstances > 0) {
            repStr = strfmt("%.0f%% 1x1", flatTelem_.cov1x1 * 100.0);
            repCol = t.good;
        } else {
            repStr = "THEATER";
            repCol = t.dim;
        }
    } else {
        repStr = std::isfinite(reprojPct) ? strfmt("%.1f%% rep", reprojPct) : std::string("\xE2\x80\x94 rep");
        repCol = std::isfinite(reprojPct) ? (hasDrops ? t.bad : (hasReproj ? t.warn : t.good)) : t.dim;
    }
    dl.textIn(font, Rect{pill.x + 154.0f * s, pill.y + 14.0f * s, 104.0f * s, 30.0f * s}, 19.0f * s,
              repCol, repStr, Align::Left, 0.35f);

    std::string gpuStr = std::isfinite(gpuMs) ? strfmt("%.1f ms", gpuMs) : std::string("\xE2\x80\x94 ms");
    Color gpuCol = (std::isfinite(gpuMs) && gpuMs > budgetMs * 0.92) ? t.warn : t.accentHi;
    dl.textIn(font, Rect{pill.x + 260.0f * s, pill.y + 14.0f * s, 92.0f * s, 30.0f * s}, 19.0f * s,
              std::isfinite(gpuMs) ? gpuCol : t.dim, gpuStr, Align::Left, 0.35f);

    // Bottom-left detail line: SRL eye res / Flat VRS window + wattage + GPU temp + drops
    std::string subLine;
    if (flatActive) {
        const char* tierLbl = flatTelem_.mode == "observe" ? "Obs"
                            : flatTelem_.cov4x4 > 0.01 ? "VRS 4x4"
                            : flatTelem_.cov2x2 > 0.01 ? "VRS 2x2"
                                                       : "VRS 1x1";
        subLine = strfmt("%ux%u %s", flatTelem_.swapW, flatTelem_.swapH, tierLbl);
        if (flatTelem_.fpsLimit >= 15u) subLine += strfmt(" \xC2\xB7 Cap %u", flatTelem_.fpsLimit);
        if (std::isfinite(hw_.gpuW)) subLine += strfmt(" \xC2\xB7 GPU %.2fW", hw_.gpuW);
    } else if (layerTelem_.valid && layerTelem_.ageSec < 5.0 && layerTelem_.appW > 0) {
        if (layerTelem_.mode == "passthru") {
            subLine = strfmt("%u\xC2\xB2 1-Pass", layerTelem_.appW);
        } else {
            subLine = strfmt("%u\xC2\xB2\xE2\x86\x92%u\xC2\xB2", layerTelem_.appW, layerTelem_.outW);
        }
    } else {
        subLine = strfmt("%.0f Hz", hzRef);
    }
    if (std::isfinite(hw_.totalW)) subLine += strfmt("  \xC2\xB7  %.1f W", hw_.totalW);
    if (std::isfinite(hw_.gpuTempC)) subLine += strfmt("  \xC2\xB7  %.0f\xC2\xB0" "C", hw_.gpuTempC);
    if (hasDrops) subLine += strfmt("  \xC2\xB7  %.1f drop/s", rt.droppedPerSec);
    dl.textIn(font, Rect{pill.x + 16.0f * s, pill.bottom() - 36.0f * s, 332.0f * s, 24.0f * s}, 16.0f * s, t.dim, subLine, Align::Left, 0.15f);

    // Right panel: rolling 96-sample (~24s @ 4 Hz) GPU frame-time + reprojection sparkline bar graph
    Rect gbox{pill.x + 354.0f * s, pill.y + 12.0f * s, pill.right() - (pill.x + 354.0f * s) - 14.0f * s, pill.h - 24.0f * s};
    dl.rrect(gbox, 12.0f * s, rgb(0x04070B, 0.88f));
    dl.stroke(gbox, 12.0f * s, 1.0f * s, withAlpha(t.strokeHi, 0.65f));

    const float padX = 8.0f * s, padY = 8.0f * s;
    float plotX = gbox.x + padX, plotY = gbox.y + padY;
    float plotW = gbox.w - 2.0f * padX, plotH = gbox.h - 2.0f * padY;
    float maxScaleMs = static_cast<float>(budgetMs * 1.5);

    float budgetY = plotY + plotH * (1.0f - static_cast<float>(budgetMs) / maxScaleMs);
    dl.rrect(Rect{plotX, budgetY, plotW, 1.2f * s}, 0.5f * s, withAlpha(t.accentHi, 0.40f));

    constexpr int kMaxBars = 96;
    float step = plotW / static_cast<float>(kMaxBars);
    float barW = std::max(1.6f * s, step - 1.0f * s);
    int count = static_cast<int>(perfHistory_.size());
    int startSlot = kMaxBars - count;
    for (int i = 0; i < count; ++i) {
        const PerfSample& ps = perfHistory_[static_cast<size_t>(i)];
        float frac = maxScaleMs > 0.1f ? std::min(1.0f, std::max(0.06f, ps.gpuMs / maxScaleMs)) : 0.1f;
        float bh = frac * plotH;
        float bx = plotX + static_cast<float>(startSlot + i) * step;
        float by = plotY + plotH - bh;
        Color bc = ps.dropped ? t.bad
                 : (ps.reprojPct >= 1.0f || ps.gpuMs > static_cast<float>(budgetMs * 0.92)) ? t.warn
                                                                                             : t.good;
        dl.rrect(Rect{bx, by, barW, bh}, 1.0f * s, withAlpha(bc, 0.92f));
    }

    dl.textIn(font, Rect{gbox.x + 8.0f * s, gbox.y + 3.0f * s, gbox.w - 16.0f * s, 16.0f * s}, 12.0f * s, withAlpha(t.dim, 0.85f),
              strfmt("GPU ms (%.1f ms @ %.0f Hz)", budgetMs, hzRef), Align::Right, 0.2f);
}

void HudApp::drawHeader(Ui& ui, const Rect& r) {
    const Theme& t = ui.theme;
    card(ui, r, "", "");
    Rect badge{r.x + 18, r.y + 14, 48, 48};
    ui.dl.shadow(Rect{badge.x, badge.y + 3, badge.w, badge.h}, 12, 6, rgb(0x000000, 0.45f));
    ui.dl.rrect(badge, 12, rgb(0x05070A), rgb(0x000000));
    ui.dl.stroke(badge, 12, 1.2f, withAlpha(t.strokeHi, 0.8f));
    drawSrlFoveaMark(ui.dl, badge.inset(10.0f));
    if (appVersion.empty()) {
        ui.dl.textIn(ui.font, Rect{r.x + 80, r.y + 14, 256, 48}, kTitle, t.text, "SRL \xC2\xB7 Upscaler", Align::Left, 0.45f);
    } else {
        ui.dl.textIn(ui.font, Rect{r.x + 80, r.y + 10, 256, 32}, kName, t.text, "SRL \xC2\xB7 Upscaler", Align::Left, 0.45f);
        bool isTag = (appVersion[0] == 'v' || (appVersion[0] >= '0' && appVersion[0] <= '9'));
        std::string verLine = appVersion;
        Color verCol = isTag ? t.accentHi : t.dim;
        if (updateState_ == UpdateState::Available && !latestRelease_.tagName.empty()) {
            verLine += " \xC2\xB7 " + latestRelease_.tagName + " ready";
            verCol = t.good;
        }
        ui.dl.textIn(ui.font, Rect{r.x + 81, r.y + 41, 260, 20}, 15.0f, verCol, verLine,
                     Align::Left, isTag ? 0.30f : 0.15f);
    }

    // In-game Perf HUD toggle + (i) tooltip + App Settings button right in the header bar
    float pfX = r.x + 344.0f;
    rowLabelInfo(ui, "header.perfhud.info", Rect{pfX, r.y + 14, 122, 48}, "Perf HUD",
                 "In-Game Performance Bar",
                 "Shows a small performance bar near the bottom of your view while playing, including FPS, frame drops, "
                 "power use, and a live frame-time graph.\n---\n"
                 "Updates passively in the background with near-zero overhead. Works in both 3D VR and Flat Theater games; "
                 "applies instantly.");
    Rect pfSw{pfX + 124.0f, r.y + 22.0f, 60.0f, 32.0f};
    if (toggle(ui, "header.perfhud", pfSw, perfOverlay_)) {
        setPerfOverlay(!perfOverlay_);
    }

    Rect setBtn{pfSw.right() + 14.0f, r.y + 17.0f, 118.0f, 42.0f};
    if (button(ui, "header.settings", setBtn, "Settings", settingsOpen_)) {
        setSettingsOpen(!settingsOpen_);
    }
    if (updateState_ == UpdateState::Available) {
        ui.dl.circle(setBtn.right() - 10.0f, setBtn.y + 10.0f, 5.0f, t.good);
    }

    // Status pills (right aligned): running game + display refresh
    uint32_t runFlatId = (!activeAppId_) ? flatSessions_.activeFlatAppId() : 0u;
    if (!activeAppId_ && !runFlatId && flatTelem_.valid && flatTelem_.ageSec < 3.5 && flatTelem_.swapW > 0u) {
        runFlatId = flatTelem_.appid;
    }
    std::string running = "No VR game running";
    if (activeAppId_) {
        const GameInfo* g = nullptr;
        for (const GameInfo& gi : games_)
            if (gi.appid == activeAppId_) g = &gi;
        running = g ? g->name : strfmt("steam.app.%u", activeAppId_);
    } else if (runFlatId) {
        const GameInfo* g = nullptr;
        for (const GameInfo& gi : games_)
            if (gi.appid == runFlatId) g = &gi;
        running = (g ? g->name : strfmt("App %u", runFlatId)) + " \xC2\xB7 Theater";
    }
    std::string hzText = displayHz_ > 1.0f ? strfmt("%.0f Hz", static_cast<double>(displayHz_)) : std::string("\xE2\x80\x94 Hz");
    struct Pill {
        std::string text;
        Color dot;
        float maxW;
    };
    Pill pills[] = {{running, (activeAppId_ || runFlatId) ? t.good : t.faint, 290}, {hzText, t.good, 110}};
    float x = r.right() - 18;
    for (int i = 1; i >= 0; --i) {
        const Pill& p = pills[i];
        float tw = std::min(p.maxW, ui.font.measure(p.text, 18));
        float w = tw + 46;
        Rect pr{x - w, r.y + 16, w, 44};
        ui.dl.rrect(pr, 22, t.well);
        ui.dl.stroke(pr, 22, 1, withAlpha(p.dot, 0.35f));
        ui.dl.circle(pr.x + 20, pr.cy(), 5.5f, p.dot);
        ui.dl.textIn(ui.font, Rect{pr.x + 34, pr.y, tw + 2, pr.h}, 18, t.text, p.text, Align::Left, 0.15f);
        x -= w + 10;
    }

    // Telemetry tiles: every metric, grouped into five large tiles.
    bool showFlatHeader = (runFlatId != 0u && flatTelem_.valid && flatTelem_.ageSec < 3.5 && flatTelem_.swapW > 0u);
    std::string backend = showFlatHeader ? std::string("Theater VRS") : backendLabel(layerTelem_);
    Color bc = showFlatHeader ? t.accentHi
             : backend == "Hexagon NPU" ? t.npu
             : backend == "Direct GLES 3.2" ? t.gles
             : backend == "Direct Vulkan" ? t.accentHi
             : backend == "Layer GPU" ? t.warn
                                      : t.faint;
    std::string eyes = showFlatHeader
                           ? strfmt("%ux%u \xC2\xB7 %.0f%% 1x1", flatTelem_.swapW, flatTelem_.swapH, flatTelem_.cov1x1 * 100.0)
                           : (layerTelem_.valid && layerTelem_.ageSec < 5.0 && layerTelem_.appW
                                  ? strfmt("%u\xC2\xB2 \xE2\x86\x92 %u\xC2\xB2", layerTelem_.appW, layerTelem_.outW)
                                  : std::string("layer inactive"));
    double budgetMs = displayHz_ > 1.0f ? 1000.0 / displayHz_ : 1000.0 / 90.0;
    double hzRef = displayHz_ > 1.0f ? displayHz_ : 90.0;
    double appFps = showFlatHeader ? flatTelem_.presentFps
                                   : (rates_.valid ? rates_.appFps : (layerTelem_.valid && layerTelem_.ageSec < 5.0 ? layerTelem_.fps : NAN));
    double reproj = rates_.valid ? rates_.reprojFps : NAN;
    double dropped = rates_.valid ? rates_.droppedPerSec : NAN;
    double gpuMs = showFlatHeader ? (flatTelem_.gpuMs > 0.01 ? flatTelem_.gpuMs : NAN)
                                  : ((vr_ && vr_->connected() && rates_.gpuMs > 0.0) ? rates_.gpuMs : NAN);
    std::string fpsSub = showFlatHeader
                             ? strfmt("passes %llu/%llu \xC2\xB7 gaze %.0fms",
                                      static_cast<unsigned long long>(flatTelem_.selectedInstances),
                                      static_cast<unsigned long long>(flatTelem_.renderingInstances),
                                      flatTelem_.gazeAgeMs)
                             : ("reproj " + fmtNum(reproj, "%.0f") + " \xC2\xB7 drop " + fmtNum(dropped, "%.0f") + "/s");
    struct Tile {
        const char* label;
        std::string value;
        Color color;
        std::string sub;
        float weight;
    };
    Tile tiles[] = {
        {"UPSCALER", backend, bc, eyes, 1.15f},
        {"FRAME RATE", std::isfinite(appFps) ? strfmt("%.0f fps", appFps) : std::string("\xE2\x80\x94"),
         std::isfinite(appFps) ? (showFlatHeader || appFps >= hzRef * 0.95 ? t.good : t.warn) : t.faint,
         fpsSub, 1.0f},
        {"GPU", std::isfinite(gpuMs) ? strfmt("%.1f ms", gpuMs) : std::string("\xE2\x80\x94"),
         std::isfinite(gpuMs) ? (gpuMs > budgetMs ? t.warn : t.text) : t.faint,
         fmtNum(hw_.gpuMhz, "%.0f") + " MHz \xC2\xB7 " + fmtNum(hw_.gpuTempC, "%.0f") + "\xC2\xB0" + "C", 1.0f},
        {"POWER", std::isfinite(hw_.totalW) ? strfmt("%.2f W", hw_.totalW) : std::string("\xE2\x80\x94"), t.text,
         "GPU " + fmtNum(hw_.gpuW, "%.1f") + " \xC2\xB7 CPU " + fmtNum(hw_.cpuW, "%.1f") + " \xC2\xB7 NSP " + fmtNum(hw_.npuW, "%.2f"),
         1.25f},
        {"FAN", fmtNum(hw_.fanRpm, "%.0f"), t.text, "rpm", 0.6f},
    };
    const int n = 5;
    const float gap = 10;
    float avail = r.w - 32 - gap * (n - 1);
    float wsum = 0;
    for (const Tile& tl : tiles) wsum += tl.weight;
    float tx = r.x + 16;
    for (int i = 0; i < n; ++i) {
        float tw = avail * tiles[i].weight / wsum;
        Rect tr{tx, r.y + 74, tw, 74};
        tx += tw + gap;
        ui.dl.rrect(tr, 14, t.well);
        ui.dl.stroke(tr, 14, 1, withAlpha(t.stroke, 0.9f));
        ui.dl.textIn(ui.font, Rect{tr.x + 14, tr.y + 7, tr.w - 24, 18}, kCaps, t.dim, tiles[i].label, Align::Left, 0.3f);
        ui.dl.textIn(ui.font, Rect{tr.x + 14, tr.y + 25, tr.w - 24, 28}, kValue,
                     tiles[i].value == "\xE2\x80\x94" ? t.faint : tiles[i].color, tiles[i].value, Align::Left, 0.4f);
        ui.dl.textIn(ui.font, Rect{tr.x + 14, tr.y + 53, tr.w - 24, 16}, 15, t.dim, tiles[i].sub, Align::Left);
    }
}

void HudApp::drawLibrary(Ui& ui, const Rect& r) {
    const Theme& t = ui.theme;
    const Color favGold = rgb(0xFFC845);
    size_t favCount = 0;
    for (const GameInfo& gi : games_) {
        if (gi.favorite) ++favCount;
    }
    card(ui, r, "LIBRARY", "");
    std::string libCount = discovering_ ? std::string("scanning\xE2\x80\xA6")
                         : favCount > 0 ? strfmt("%zu fav \xC2\xB7 %zu titles", favCount, games_.size())
                                        : strfmt("%zu titles", games_.size());
    ui.dl.textIn(ui.font, Rect{r.x + 120, r.y + 14, r.w - 186, 22}, kCaps, t.faint, libCount, Align::Right);
    Rect refresh{r.right() - 58, r.y + 8, 40, 34};
    Ui::Hit rh = ui.interact("library.refresh", refresh, !discovering_);
    if (rh.hovered) ui.dl.rrect(refresh, 10, rgb(0xFFFFFF, 0.08f));
    float spin = discovering_ ? static_cast<float>(std::fmod(nowMs_ * 0.006, 6.2831853)) : 0.0f;
    Color ic = rh.hovered ? t.text : t.dim;
    float a1 = 5.3f + spin;
    float cx = refresh.cx(), cy = refresh.cy(), rad = 9.0f;
    ui.dl.arc(cx, cy, rad, 2.6f, 0.6f + spin, a1, ic);
    float ex = cx + rad * std::cos(a1), ey = cy + rad * std::sin(a1);
    float tx = -std::sin(a1), ty = std::cos(a1);
    ui.dl.line(ex, ey, ex - 5.5f * tx - 4.5f * std::cos(a1), ey - 5.5f * ty - 4.5f * std::sin(a1), 2.6f, ic);
    ui.dl.line(ex, ey, ex - 5.5f * tx + 4.5f * std::cos(a1), ey - 5.5f * ty + 4.5f * std::sin(a1), 2.6f, ic);
    if (discovering_) ui.requestFrame();
    if (rh.clicked) refreshGames();

    Rect content{r.x + 10, r.y + 52, r.w - 20, r.h - 62};
    std::vector<uint32_t> ids{0};
    for (const GameInfo& g : games_) ids.push_back(g.appid);
    const float rowH = 68, gap = 8;
    float contentH = static_cast<float>(ids.size()) * (rowH + gap) - gap;
    float maxScroll = std::max(0.0f, contentH - content.h);
    float delta = ui.scrollFor("library.scroll", content);
    listScrollTarget_ = std::max(0.0, std::min(static_cast<double>(maxScroll), listScrollTarget_ + delta));
    listScroll_ = ui.dragScrolling("library.scroll") ? ui.animSnap("library.scrollAnim", static_cast<float>(listScrollTarget_))
                                                     : ui.anim("library.scrollAnim", static_cast<float>(listScrollTarget_), 18.0f);

    std::time_t nowT = std::time(nullptr);
    uint64_t nowEpoch = nowT > 0 ? static_cast<uint64_t>(nowT) : 0ULL;
    uint32_t toggledFavAppId = 0;

    ui.pushClip(content);
    for (size_t i = 0; i < ids.size(); ++i) {
        uint32_t id = ids[i];
        Rect row{content.x, content.y + static_cast<float>(i) * (rowH + gap) - static_cast<float>(listScroll_), content.w, rowH};
        if (row.bottom() < content.y || row.y > content.bottom()) continue;

        const GameInfo* g = nullptr;
        for (const GameInfo& gi : games_)
            if (gi.appid == id) g = &gi;

        // Non-overlapping row-select rect + right-side Favorite star button (`game.fav.<id>`)
        Rect selectRect = g ? Rect{row.x, row.y, row.w - 42.0f, row.h} : row;
        Ui::Hit h = ui.interact(strfmt("game.%u", id), selectRect);
        Rect favBtn{row.right() - 40.0f, row.cy() - 18.0f, 36.0f, 36.0f};
        Ui::Hit fh = g ? ui.interact(strfmt("game.fav.%u", id), favBtn) : Ui::Hit{};

        bool sel = !settingsOpen_ && id == selected_;
        bool isFav = g && g->favorite;
        float hv = ui.anim(strfmt("game.%u#hover", id), (h.hovered || fh.hovered) ? 1.0f : 0.0f);
        if (sel) {
            ui.dl.rrect(row, 14, withAlpha(t.accent, 0.22f), withAlpha(t.accent, 0.10f));
            ui.dl.stroke(row, 14, 1, withAlpha(isFav ? favGold : t.accentHi, 0.65f));
            ui.dl.rrect(Rect{row.x + 6, row.y + 16, 5, rowH - 32}, 2.5f, isFav ? favGold : t.accentHi);
        } else {
            if (isFav) {
                ui.dl.rrect(row, 14, withAlpha(favGold, 0.05f + 0.05f * hv));
                ui.dl.stroke(row, 14, 1, withAlpha(favGold, 0.22f));
            } else if (hv > 0.01f) {
                ui.dl.rrect(row, 14, rgb(0xFFFFFF, 0.06f * hv));
            }
        }

        std::string name = g ? g->name : std::string("Global defaults");
        std::string sub = g ? std::string(runtimeLabel(g->runtime)) : std::string("inherited by new games");
        if (g && g->lastPlayed > 0ULL) {
            std::string ago = formatRelativeLastPlayed(g->lastPlayed, nowEpoch);
            if (!ago.empty()) sub += " \xC2\xB7 " + ago;
        }
        bool running = id && (id == activeAppId_ ||
                              (g && usesFlatTheaterBroker(g->runtime) && id == flatSessions_.activeFlatAppId()));
        float rightW = !g ? 24.0f : (running ? 132.0f : 68.0f);
        ui.dl.textIn(ui.font, Rect{row.x + 22, row.y + 8, row.w - 26 - rightW, 30}, 21, g && !g->supported() ? t.dim : t.text,
                     name, Align::Left, sel ? 0.35f : 0.15f);
        ui.dl.textIn(ui.font, Rect{row.x + 22, row.y + 39, row.w - 26 - rightW, 20}, kSmall, t.dim, sub, Align::Left);

        if (running) {
            Rect pill{favBtn.x - 84.0f, row.cy() - 13.0f, 78.0f, 26.0f};
            ui.dl.rrect(pill, 13, withAlpha(t.good, 0.18f));
            ui.dl.stroke(pill, 13, 1, withAlpha(t.good, 0.6f));
            ui.dl.textIn(ui.font, pill, 12, t.good, "RUNNING", Align::Center, 0.4f);
        } else if (g) {
            Color dot = !g->supported() ? t.faint : g->enabled ? t.good : t.strokeHi;
            float dotX = favBtn.x - 12.0f;
            ui.dl.circle(dotX, row.cy(), 5.8f, dot);
            if (g->enabled) ui.dl.circle(dotX, row.cy(), 10.0f, withAlpha(t.good, 0.18f));
        }

        if (g) {
            if (fh.hovered) ui.dl.rrect(favBtn, 10, rgb(0xFFFFFF, 0.09f));
            Color starCol = isFav ? favGold : (fh.hovered ? t.text : withAlpha(t.dim, sel || hv > 0.05f ? 0.65f : 0.32f));
            drawFavoriteStar(ui.dl, favBtn.cx(), favBtn.cy(), 8.4f, isFav, starCol);
            if (fh.clicked) toggledFavAppId = id;
        }

        // Subtle gold separator line at the bottom of the Favorites sublist
        if (isFav && i + 1 < ids.size()) {
            const GameInfo* nextG = nullptr;
            for (const GameInfo& gi : games_)
                if (gi.appid == ids[i + 1]) nextG = &gi;
            if (nextG && !nextG->favorite) {
                ui.dl.rrect(Rect{row.x + 14.0f, row.bottom() + 3.5f, row.w - 28.0f, 1.0f}, 0.5f, withAlpha(favGold, 0.32f));
            }
        }

        if (h.clicked && (id != selected_ || settingsOpen_)) {
            settingsOpen_ = false;
            selectApp(id);
        }
    }
    if (games_.empty()) {
        Rect msg{content.x, content.y + rowH + gap + 24, content.w, 28};
        ui.dl.textIn(ui.font, msg, 18, t.faint, discovering_ ? "Scanning Steam library\xE2\x80\xA6" : "No installed titles found",
                     Align::Center);
    }
    ui.popClip();
    if (maxScroll > 0) {
        float barH = std::max(40.0f, content.h * content.h / contentH);
        float by = content.y + (content.h - barH) * static_cast<float>(listScroll_ / maxScroll);
        ui.dl.rrect(Rect{r.right() - 7, by, 4, barH}, 2, withAlpha(t.strokeHi, 0.9f));
    }
    if (toggledFavAppId) toggleFavorite(toggledFavAppId);
}

void HudApp::drawGameHeader(Ui& ui, const Rect& r) {
    const Theme& t = ui.theme;
    card(ui, r, "", "");
    const GameInfo* g = selectedGame();
    bool isFlat = g && usesFlatTheaterBroker(g->runtime);
    bool isHybrid = g && g->supportsHybridFlat;
    std::string name = g ? g->name : std::string("Global defaults");
    std::string sub = g ? (isFlat ? strfmt("%sFlat \xC2\xB7 SteamVR Theater \xC2\xB7 AppID %u",
                                           isHybrid ? "Hybrid \xC2\xB7 " : "", g->appid)
                                  : strfmt("%s%s \xC2\xB7 AppID %u",
                                           isHybrid ? "Hybrid \xC2\xB7 " : "", runtimeLabel(g->runtime), g->appid))
                        : std::string("Inherited automatically when you enable upscale on a new game");
    float rightW = !g ? 270.0f : (isHybrid ? 618.0f : 476.0f);
    ui.dl.textIn(ui.font, Rect{r.x + 24, r.y + 8, r.w - rightW - 30, 34}, kName, t.text, name, Align::Left, 0.45f);
    ui.dl.textIn(ui.font, Rect{r.x + 24, r.y + 44, r.w - rightW - 30, 22}, kSmall, isFlat ? t.warn : t.dim, sub, Align::Left);

    if (!g) return;
    if (!g->supported()) {
        Rect pill{r.right() - 262, r.cy() - 20, 242, 40};
        ui.dl.rrect(pill, 20, withAlpha(t.warn, 0.14f));
        ui.dl.stroke(pill, 20, 1, withAlpha(t.warn, 0.5f));
        ui.dl.textIn(ui.font, pill, kSmall, t.warn, "OpenVR-only \xC2\xB7 not supported", Align::Center, 0.3f);
        return;
    }
    Rect sw{r.right() - 20 - 74, r.cy() - 20, 74, 40};
    if (toggle(ui, "game.enable", sw, g->enabled, !enableBusy_ && !launchBusy_)) setEnabled(!g->enabled);
    rightLabelInfo(ui, "game.enable.info", Rect{sw.x - 190, r.y + 8, 178, 30}, "Enable upscale",
                   g->enabled ? t.text : t.dim, "Enable Upscale & Optimizations",
                   "Turns super-resolution and eye-tracked performance optimizations on or off for this game. "
                   "Turning it off puts the game 100% back to its original stock settings.\n---\n"
                   "Stages the upscaler layer into Steam Launch Options and manages per-game SteamVR video overrides. "
                   "Toggle before launching the game.");
    std::string subState = enableBusy_ ? "Applying\xE2\x80\xA6" : (g->enabled ? "Active \xC2\xB7 Ready" : "Off \xC2\xB7 Stock game");
    ui.dl.textIn(ui.font, Rect{sw.x - 190, r.y + 42, 178, 20}, kCaps, g->enabled ? t.good : t.faint, subState, Align::Right);

    bool isRunning = (g->appid == activeAppId_) || (isFlat && g->appid == flatSessions_.activeFlatAppId());
    bool isLaunchLocked = launchBusy_ || (launchLockAppId_ != 0 && nowMs_ < launchLockUntilMs_ && !isRunning);
    bool showLaunchSpin = launchBusy_ || (launchLockAppId_ == g->appid && nowMs_ < launchLockUntilMs_ && !isRunning);
    std::string launchLbl = isLaunchLocked ? "Starting\xE2\x80\xA6" : (isRunning ? "Running" : "Launch");
    Rect launchBtn{sw.x - 200 - 134, r.cy() - 21, 134, 42};
    if (button(ui, "game.launch", launchBtn, launchLbl, /*primary=*/!isRunning && !isLaunchLocked,
               !enableBusy_ && !isLaunchLocked && !isRunning, showLaunchSpin)) {
        launchSelected();
    }

    float leftAnchorX = launchBtn.x;
    if (isHybrid) {
        static const std::vector<std::string> kHybridModes = {"VR", "Flat"};
        Rect modeSeg{launchBtn.x - 10.0f - 132.0f, r.cy() - 20.0f, 132.0f, 40.0f};
        int hm = segmented(ui, "game.hybridmode", modeSeg, kHybridModes, isFlat ? 1 : 0, !enableBusy_ && !launchBusy_);
        if (hm >= 0) {
            setHybridFlatMode(hm == 1);
        }
        leftAnchorX = modeSeg.x;
    }

    // Header Favorite pin button (`game.fav`) right next to Launch / VR-Flat pill
    Rect favHdr{leftAnchorX - 8.0f - 40.0f, r.cy() - 20.0f, 40.0f, 40.0f};
    Ui::Hit fh = ui.interact("game.fav", favHdr);
    const Color favGold = rgb(0xFFC845);
    ui.dl.rrect(favHdr, 12.0f, g->favorite ? withAlpha(favGold, 0.16f) : (fh.hovered ? rgb(0xFFFFFF, 0.10f) : t.well));
    ui.dl.stroke(favHdr, 12.0f, 1.0f, g->favorite ? withAlpha(favGold, 0.65f) : withAlpha(t.strokeHi, 0.7f));
    drawFavoriteStar(ui.dl, favHdr.cx(), favHdr.cy(), 9.2f, g->favorite, g->favorite ? favGold : (fh.hovered ? t.text : t.dim));
    if (fh.clicked) toggleFavorite(g->appid);
}

void HudApp::drawPresets(Ui& ui, const Rect& r) {
    const Theme& t = ui.theme;
    std::vector<const Preset*> presets = curatedPresetsForApp(selected_);
    card(ui, r, "CURATED PRESETS", "User save slots (1\xE2\x80\x93" "3) on roadmap");
    if (presets.empty()) {
        if (r.h <= 72.0f) {
            ui.dl.textIn(ui.font, Rect{r.x + 22, r.y + 33, r.w - 44, 20}, kSmall, t.dim,
                         "No curated presets verified for this title yet \xE2\x80\x94 choose Mode & Display res below",
                         Align::Left);
            return;
        }
        Rect well{r.x + 18, r.y + 40, r.w - 36, r.h - 52};
        ui.dl.rrect(well, 14, withAlpha(t.well, 0.7f));
        ui.dl.stroke(well, 14, 1.0f, withAlpha(t.stroke, 0.8f));
        const char* line1 = selected_ == 0
                                ? "Select a game to view its hardware-verified curated presets"
                                : "No curated presets verified for this title yet";
        ui.dl.textIn(ui.font, Rect{well.x + 16, well.y + 10, well.w - 32, 24}, kBody, t.dim, line1, Align::Center, 0.2f);
        ui.dl.textIn(ui.font, Rect{well.x + 16, well.y + 36, well.w - 32, 20}, kSmall, t.faint,
                     "Tune Live Settings below \xE2\x80\x94 3 custom per-game save slots coming soon", Align::Center);
        return;
    }
    bool lockedOff = isSelectedUpscalerOff();
    int active = matchingPreset();
    int count = static_cast<int>(presets.size());
    const float gap = 12;
    float w = (r.w - 36 - gap * static_cast<float>(count - 1)) / static_cast<float>(count);
    for (int i = 0; i < count; ++i) {
        const Preset& p = *presets[static_cast<size_t>(i)];
        Rect c{r.x + 18 + (w + gap) * static_cast<float>(i), r.y + 38, w, r.h - 48};
        std::string id = strfmt("preset.%d", i);
        Ui::Hit h = ui.interact(id, c);
        float hv = ui.anim(id + "#hover", (!lockedOff && h.hovered) ? 1.0f : 0.0f);
        bool on = (!lockedOff && i == active);
        float k = ui.anim(id + "#on", on ? 1.0f : 0.0f, 14.0f);
        ui.dl.shadow(Rect{c.x, c.y + 3 + 2 * hv, c.w, c.h}, 14, 6 + 6 * hv, rgb(0x000000, 0.30f + 0.15f * hv));
        ui.dl.rrect(c, 14, lerp(lerp(t.panelHi, rgb(0x26323F), hv), t.accentDeep, 0.55f * k),
                    lerp(lerp(t.well, t.panel, hv), rgb(0x0E2236), 0.6f * k));
        ui.dl.stroke(c, 14, on ? 2.0f : 1.0f, on ? t.accentHi : lerp(t.stroke, t.strokeHi, hv));
        Color accent = lockedOff ? t.faint : (i == 0 ? t.good : (i == 1 ? t.accentHi : t.warn));
        if (on) {
            float ccx = c.right() - 20, ccy = c.y + 18;
            ui.dl.circle(ccx, ccy, 10, t.accent);
            ui.dl.line(ccx - 4.5f, ccy, ccx - 1, ccy + 3.5f, 2.4f, rgb(0xFFFFFF));
            ui.dl.line(ccx - 1, ccy + 3.5f, ccx + 5, ccy - 3.5f, 2.4f, rgb(0xFFFFFF));
        }
        ui.dl.textIn(ui.font, Rect{c.x + 14, c.y + 4, c.w - 46, 19}, kSmall, accent, p.caption, Align::Left, 0.45f);
        ui.dl.textIn(ui.font, Rect{c.x + 14, c.y + 23, c.w - 22, 23}, kBody, lockedOff ? t.dim : t.text, p.name, Align::Left, 0.4f);
        ui.dl.textIn(ui.font, Rect{c.x + 14, c.y + 45, c.w - 22, 17}, 15, lockedOff ? t.faint : t.dim, p.detail, Align::Left);
        if (h.clicked) applyPreset(i);
    }
}

float HudApp::liveCardHeight() const {
    const GameInfo* g = selectedGame();
    bool isOpenVr = !g || (g->runtime == GameRuntime::OpenVrLegacy);
    bool isSourceEngine = g && (g->engineProfile == SF_ENGINE_SOURCE_DXVK9 || !findSourceBoostCfgDir(g->installDir).empty());
    bool isOnePassPassthru = (baseMode(live_.mode) == "passthru");
    float h = 38.0f;
    h += 47.0f;                          // Upscale mode row (always surfaced on main card!)
    if (!isOnePassPassthru) h += 47.0f;  // Foveal size row (hidden when 1-Pass Fuse uses SteamVR's lens mesh)
    h += 42.0f;                          // Sharpness row
    if (!advanced_) return h + 9.0f;
    h += 17.0f;                          // Divider
    h += 48.0f;                          // Eye track + Eye-track debug row (same lane!)
    if (isOpenVr || isSourceEngine) h += 48.0f; // Zero-copy (+ Foliage AA on Source) row
    h += 28.0f;                          // Summary caption footer
    return h;
}

float HudApp::nextLaunchCardHeight() const {
    const GameInfo* g = selectedGame();
    bool isOpenVr = !g || (g->runtime == GameRuntime::OpenVrLegacy);
    std::string algo = effectiveAlgoForLive(live_, isOpenVr);
    bool showFuseToggle = (algo != "fgpu");
    float h = 36.0f + 40.0f;             // Render res row
    if (selected_ != 0) {
        h += 45.0f;                      // Display res + 1-Pass Fuse row
        h += 45.0f;                      // Refresh rate (Hz) row
    } else if (showFuseToggle) {
        h += 45.0f;                      // Global 1-Pass Fuse row
    }
    if (g != nullptr && g->supported()) {
        h += 51.0f;                      // Per-platform optimization row (Foveated shading / CPU affinity + Scene VRS or Boost)
        if (g->runtime != GameRuntime::LeptonAndroid && g->supportsBoostCfg) {
            h += 45.0f;                  // Extra Scene VRS row beneath CPU affinity + Boost on Source titles
        }
    }
    return h + 8.0f;
}

void HudApp::drawLive(Ui& ui, const Rect& r) {
    const Theme& t = ui.theme;
    card(ui, r, "IMAGE & UPSCALING \xC2\xB7 LIVE", "");
    const GameInfo* g = selectedGame();
    bool enabled = !g || g->supported();
    bool isOpenVr = !g || (g->runtime == GameRuntime::OpenVrLegacy);
    bool isSourceEngine = g && (g->engineProfile == SF_ENGINE_SOURCE_DXVK9 || !findSourceBoostCfgDir(g->installDir).empty());
    const float lw = 192, x0 = 22, rowH = 42;
    float cw = r.w - x0 - lw - 22;

    // Advanced settings toggler (card header, right)
    Rect advSw{r.right() - 22 - 60, r.y + 7, 60, 30};
    ui.dl.textIn(ui.font, Rect{advSw.x - 170, advSw.y, 158, advSw.h}, kSmall, advanced_ ? t.text : t.dim, "Advanced settings",
                 Align::Right, 0.2f);
    if (toggle(ui, "live.advanced", advSw, advanced_)) {
        advanced_ = !advanced_;
        revealAdvanced_ = advanced_;
    }

    float y = r.y + 38;
    bool rel = false;
    float sw = cw - 110;
    bool isOnePassPassthru = (baseMode(live_.mode) == "passthru");
    std::string algo = effectiveAlgoForLive(live_, isOpenVr);
    bool compFuseOn = live_.getExtraInt("compfuse", 0) != 0 || isOnePassPassthru;

    // Upscale mode — always visible on the main card
    rowLabelInfo(ui, "live.mode.info", Rect{r.x + x0, y, lw, rowH}, "Upscale mode", "Upscaling Filter",
                 "Picks how lower-resolution frames are sharpened to look clear in the headset. Use SGSR 1 for "
                 "realistic 3D worlds, Crisp for stylized art and sharp text, or SGSR 2 for extra motion stability.\n---\n"
                 "SGSR 1: edge-directed spatial upscale. Crisp: vector edge reconstruction. bRCAS: 5-tap bicubic + "
                 "contrast sharpening (2-pass only)." +
                     std::string(isOpenVr ? " SGSR 2: temporal upscale using depth and motion (OpenVR)." : ""));
    const std::vector<std::string>& modeOpts = isOpenVr ? kModeOptsOpenVr : kModeOptsOpenXr;
    int modeIdx = algo == "sgsr1" ? 0
                : algo == "crisp" ? 1
                : algo == "fgpu"  ? 2
                : (algo == "sgsr2" && isOpenVr) ? 3 : -1;
    float modeBarW = std::min(isOpenVr ? 540.0f : 420.0f, cw);
    int nm = segmented(ui, "live.mode", Rect{r.x + x0 + lw, y + 2, modeBarW, rowH - 4}, modeOpts, modeIdx, enabled);
    if (nm >= 0) {
        LiveConfig c = live_;
        std::string nb = nm == 0 ? "sgsr1" : nm == 1 ? "crisp" : nm == 2 ? "fgpu" : "sgsr2";
        if (nb == "crisp") {
            c.setExtra("compalgo", "crisp");
        } else {
            c.setExtra("compalgo", "calm");
        }
        if (nb == "fgpu") {
            c.mode = "fgpu";
            c.setExtra("compfuse", "0");
        } else if (nb == "sgsr2") {
            c.mode = "sgsr2";
        } else if (compFuseOn) {
            c.mode = "passthru";
            c.setExtra("compfuse", "1");
        } else {
            c.mode = nb;
        }
        setLive(c, true);
    }
    y += rowH + 5;

    // Focus size (shown when running 2-pass In-Layer or SGSR 2; hidden when 1-Pass Fuse uses SteamVR's lens mesh)
    if (!isOnePassPassthru) {
        rowLabelInfo(ui, "live.roi.info", Rect{r.x + x0, y, lw, rowH}, "Focus size", "Eye-Focus Area Size",
                     "Controls how wide the sharp focus area around your eyes is. Raise it if edges near the side "
                     "of your view look soft; lower it to gain extra FPS.\n---\n"
                     "Diameter (in render pixels) of the full-quality upscale circle in 2-pass and SGSR 2 modes. "
                     "Pixels outside this circle use fast bilinear filtering; hidden when 1-Pass Fuse uses SteamVR's lens mesh.");
        double roi = live_.roi;
        if (slider(ui, "live.roi", Rect{r.x + x0 + lw, y, sw, rowH}, roi, 128, 1536, 4, enabled, rel) || rel) {
            LiveConfig c = live_;
            c.roi = static_cast<int>(roi);
            setLive(c, rel);
        }
        ui.dl.textIn(ui.font, Rect{r.x + x0 + lw + sw, y, 110, rowH}, 22, t.text, strfmt("%d px", live_.roi), Align::Right, 0.4f);
        y += rowH + 5;
    }

    // Sharpness
    rowLabelInfo(ui, "live.sharpness.info", Rect{r.x + x0, y, lw, rowH}, "Sharpness", "Edge Sharpness",
                 "Adjusts how crisp edges and fine textures look. Turn it down if you notice shimmering or halos; "
                 "turn it up for sharper detail.\n---\n"
                 "Controls edge-reconstruction gain (0.00\xE2\x80\x93" "1.50) in 2-pass modes, or selects Soft (<0.28), "
                 "Medium (0.28\xE2\x80\x93" "0.62), or High (>0.62) in 1-Pass Fuse. Applies instantly.");
    double sh = live_.sharpness;
    if (slider(ui, "live.sharpness", Rect{r.x + x0 + lw, y, sw, rowH}, sh, 0.0, 1.5, 0.05, enabled, rel) || rel) {
        LiveConfig c = live_;
        c.sharpness = sh;
        setLive(c, rel);
    }
    ui.dl.textIn(ui.font, Rect{r.x + x0 + lw + sw, y, 110, rowH}, 22, t.text, strfmt("%.2f", live_.sharpness), Align::Right, 0.4f);

    if (!advanced_) return;

    // Advanced controls
    y += rowH + 8;
    ui.dl.rrect(Rect{r.x + x0, y, r.w - 2 * x0, 1}, 0.5f, withAlpha(t.strokeHi, 0.8f));
    y += 8;

    // Lane 1: Eye track (left) + Eye-track debug (right)
    rowLabelInfo(ui, "live.eyetrack.info", Rect{r.x + x0, y, lw, rowH}, "Eye track", "Eye-Tracked Focus",
                 "Keeps maximum sharpness right where your eyes are looking instead of only in the center of the lens.\n---\n"
                 "Steers the upscaler's sharp focus circle and Scene VRS using real-time eye gaze (on by default). "
                 "When off, the sharp circle stays locked to the optical center.");
    bool eyeTrackOn = live_.getExtraInt("eyetrack", 0) != 0;
    Rect etSw{r.x + x0 + lw, y + (rowH - 32) * 0.5f, 60, 32};
    if (toggle(ui, "live.eyetrack", etSw, eyeTrackOn, enabled)) {
        LiveConfig c = live_;
        c.setExtra("eyetrack", eyeTrackOn ? "0" : "1");
        setLive(c, true);
    }
    ui.dl.textIn(ui.font, Rect{etSw.right() + 12, y, 150, rowH}, kSmall, eyeTrackOn ? t.good : t.dim,
                 eyeTrackOn ? "Dynamic Gaze" : "Fixed Center", Align::Left, 0.2f);

    float etDivX = etSw.right() + 170.0f;
    ui.dl.rrect(Rect{etDivX - 0.5f, y + 8, 1, rowH - 16}, 0.5f, withAlpha(t.stroke, 0.8f));

    bool hudOn = live_.hud != 0;
    Rect hudSw{r.right() - 22 - 60, y + (rowH - 32) * 0.5f, 60, 32};
    rightLabelInfo(ui, "live.hud.info", Rect{hudSw.x - 210, y, 198, rowH}, "Eye-track debug",
                   hudOn ? t.accentHi : t.dim, "Eye-Track Debug Circle",
                   "Draws a visible circle around the area currently following your eyes so you can confirm eye tracking "
                   "is active and centered.\n---\n"
                   "Renders a live diagnostic ring along the active foveal boundary inside the upscaler or compositor "
                   "lens pass. Applies instantly.");
    if (toggle(ui, "live.hud", hudSw, hudOn, enabled)) {
        LiveConfig c = live_;
        c.hud = hudOn ? 0 : 1;
        setLive(c, true);
    }

    if (isOpenVr || isSourceEngine) {
        y += rowH + 6;
        if (isOpenVr) {
            rowLabelInfo(ui, "live.zerocopy.info", Rect{r.x + x0, y, lw, rowH}, "Zero-copy", "Direct Frame Submission",
                         "Sends finished frames straight to SteamVR without an extra memory copy, saving GPU time and battery.\n---\n"
                         "Writes upscaled eye textures directly into SteamVR's shared submission ring instead of an "
                         "intermediate copy buffer (on by default; turn off only if an older OpenVR mod flickers).");
            bool zeroCopyOn = live_.getExtraInt("zerocopy", 0) != 0;
            Rect zcSw{r.x + x0 + lw, y + (rowH - 32) * 0.5f, 60, 32};
            if (toggle(ui, "live.zerocopy", zcSw, zeroCopyOn, enabled)) {
                LiveConfig c = live_;
                c.setExtra("zerocopy", zeroCopyOn ? "0" : "1");
                setLive(c, true);
            }
            ui.dl.textIn(ui.font, Rect{zcSw.right() + 12, y, 150, rowH}, kSmall, zeroCopyOn ? t.good : t.dim,
                         zeroCopyOn ? "Direct Submit" : "Ring + Copy", Align::Left, 0.2f);
        }

        if (isSourceEngine) {
            bool alphaGazeOn = live_.getExtraInt("alphagaze", 0) != 0;
            static const char* kAlphaTipTitle = "Gaze Foliage & Grate Smoothing";
            static const char* kAlphaTipBody =
                "Smooths out shimmery fences, grates, and tree leaves where you are looking without slowing down "
                "the rest of the screen.\n---\n"
                "Upgrades Source Engine alpha-tested surfaces to multi-sample alpha-to-coverage inside your gaze "
                "circle while keeping peripheral alpha single-sampled.";
            if (isOpenVr) {
                ui.dl.rrect(Rect{etDivX - 0.5f, y + 8, 1, rowH - 16}, 0.5f, withAlpha(t.stroke, 0.8f));
                Rect agSw{r.right() - 22 - 60, y + (rowH - 32) * 0.5f, 60, 32};
                rightLabelInfo(ui, "live.alphagaze.info", Rect{agSw.x - 196, y, 184, rowH}, "Foliage AA",
                               alphaGazeOn ? t.good : t.dim, kAlphaTipTitle, kAlphaTipBody);
                if (toggle(ui, "live.alphagaze", agSw, alphaGazeOn, enabled)) {
                    LiveConfig c = live_;
                    c.setExtra("alphagaze", alphaGazeOn ? "0" : "1");
                    setLive(c, true);
                }
            } else {
                rowLabelInfo(ui, "live.alphagaze.info", Rect{r.x + x0, y, lw, rowH}, "Foliage AA",
                             kAlphaTipTitle, kAlphaTipBody);
                Rect agSw{r.x + x0 + lw, y + (rowH - 32) * 0.5f, 60, 32};
                if (toggle(ui, "live.alphagaze", agSw, alphaGazeOn, enabled)) {
                    LiveConfig c = live_;
                    c.setExtra("alphagaze", alphaGazeOn ? "0" : "1");
                    setLive(c, true);
                }
            }
        }
    }

    y += rowH + 6;
    std::string singleDesc = isOnePassPassthru
                               ? (algo == "crisp"
                                      ? "1-Pass Direct \xC2\xB7 Crisp fused inside SteamVR compositor"
                                      : "1-Pass Direct \xC2\xB7 Calm SGSR 1 fused inside SteamVR compositor")
                           : algo == "crisp" ? "2-Pass In-Layer \xC2\xB7 Crisp RGB vector reconstruction"
                           : algo == "fgpu"  ? "2-Pass In-Layer \xC2\xB7 5-tap bicubic + AMD RCAS"
                           : algo == "sgsr2" ? "Temporal SGSR 2" + std::string(compFuseOn ? " + Calm compositor lens pass" : "")
                                             : "2-Pass In-Layer \xC2\xB7 Eye-tracked SGSR 1";
    ui.dl.textIn(ui.font, Rect{r.x + x0, y, r.w - 2 * x0, 18}, kCaps, t.faint,
                 singleDesc + (footerInfo.empty() ? std::string() : "  \xC2\xB7  " + footerInfo),
                 Align::Left);
}

void HudApp::drawNextLaunch(Ui& ui, const Rect& r) {
    const Theme& t = ui.theme;
    card(ui, r, "RESOLUTION & PERFORMANCE",
         selected_ ? "Resolutions & Hz on next launch \xC2\xB7 1-Pass live" : "default settings inherited by new games");
    const GameInfo* g = selectedGame();
    bool enabled = !g || g->supported();
    bool isOpenVr = !g || (g->runtime == GameRuntime::OpenVrLegacy);
    std::string algo = effectiveAlgoForLive(live_, isOpenVr);
    bool isOnePassPassthru = (baseMode(live_.mode) == "passthru");
    bool compFuseOn = live_.getExtraInt("compfuse", 0) != 0 || isOnePassPassthru;
    bool showFuseToggle = (algo != "fgpu");
    const float lw = 192, x0 = 22, rowH = 40;
    float cw = r.w - x0 - lw - 22;

    auto handleFuseClick = [&]() {
        LiveConfig c = live_;
        bool nextFuse = !compFuseOn;
        c.setExtra("compfuse", nextFuse ? "1" : "0");
        if (algo == "crisp" || algo == "sgsr1") {
            c.setExtra("compalgo", algo == "crisp" ? "crisp" : "calm");
            c.mode = nextFuse ? "passthru" : algo;
        }
        setLive(c, true);
    };

    static const char* kFuseTipTitle = "1-Pass Compositor Fuse";
    static const char* kFuseTipBody =
        "Combines upscaling into SteamVR's final lens step to save significant GPU power and unlock higher frame "
        "rates like 90\xE2\x80\x93" "120 Hz.\n---\n"
        "For SGSR 1 and Crisp, skips the intermediate Display res buffer completely and upscales in a single "
        "compositor pass (on by default). For SGSR 2, replaces SteamVR's default lens sharpen with a clean filter.";

    float y = r.y + 36;
    rowLabelInfo(ui, "next.render.info", Rect{r.x + x0, y, lw, rowH}, "Render res", "Internal Game Render Resolution",
                 "Sets the internal resolution the game renders at before upscaling. Lower numbers boost FPS and "
                 "battery life; higher numbers give cleaner fine detail.\n---\n"
                 "Overrides the per-eye render target size reported to the game on launch (1728 is the default "
                 "sweet spot for standalone titles). Takes effect on next game launch.");
    std::vector<std::string> rp;
    for (int px : kRenderPxOptions) rp.push_back(std::to_string(px));
    float segW = cw - 112;
    int ri = segmented(ui, "next.render", Rect{r.x + x0 + lw, y + 2, segW, rowH - 4}, rp, indexOf(kRenderPxOptions, live_.renderPx),
                       enabled);
    if (ri >= 0) {
        LiveConfig c = live_;
        c.renderPx = kRenderPxOptions[ri];
        if (targetPx_ > 0) {
            double raw = std::round((static_cast<double>(c.renderPx) / static_cast<double>(targetPx_)) * 10000.0) / 10000.0;
            c.scale = std::min(1.0, std::max(0.35, raw));
        }
        setLive(c, true);
    }
    std::string scaleText = isOnePassPassthru
                                ? std::string("1-Pass")
                                : (live_.renderPx > 0 && targetPx_ > 0
                                       ? strfmt("\xC3\x97%.2f", static_cast<double>(live_.renderPx) / targetPx_)
                                       : strfmt("\xC3\x97%.2f", live_.scale));
    ui.dl.textIn(ui.font, Rect{r.x + x0 + lw + segW, y, 112, rowH}, isOnePassPassthru ? kSmall : 22.0f,
                 isOnePassPassthru ? t.good : t.text, scaleText, Align::Right, 0.35f);

    if (selected_ != 0) {
        bool vrOk = enabled;
        bool targetOverriddenByFuse = !isSelectedUpscalerOff() && isOnePassPassthru;
        y += rowH + 5;
        rowLabelInfo(ui, "next.target.info", Rect{r.x + x0, y, lw, rowH}, "Display res", "2-Pass Output Resolution",
                     "Sets the output resolution when using 2-pass upscaling. Automatically disabled when 1-Pass Fuse "
                     "is on, since 1-Pass outputs straight to the headset lenses.\n---\n"
                     "Sets SteamVR's per-game resolutionOverride for the intermediate upscale buffer (used by 2-pass "
                     "modes and SGSR 2). Takes effect on next game launch.");
        std::vector<std::string> tp;
        for (int px : kTargetPxOptions) tp.push_back(std::to_string(px));
        float tW = showFuseToggle ? 352.0f : cw;
        int ti = segmented(ui, "next.target", Rect{r.x + x0 + lw, y + 2, tW, rowH - 4}, tp,
                           (vrOk && hasResOverride_ && !targetOverriddenByFuse) ? indexOf(kTargetPxOptions, targetPx_) : -1,
                           vrOk && !targetOverriddenByFuse);
        if (ti >= 0) setTargetPx(kTargetPxOptions[ti]);

        if (showFuseToggle) {
            float divX = r.x + x0 + lw + tW + 12.0f;
            ui.dl.rrect(Rect{divX - 0.5f, y + 8, 1, rowH - 16}, 0.5f, withAlpha(t.stroke, 0.8f));
            Rect cfSw{r.right() - 22 - 60, y + (rowH - 32) * 0.5f, 60, 32};
            rightLabelInfo(ui, "live.compfuse.info", Rect{cfSw.x - 190, y, 178, rowH}, "1-Pass Fuse",
                           compFuseOn ? t.good : t.dim, kFuseTipTitle, kFuseTipBody);
            if (toggle(ui, "live.compfuse", cfSw, compFuseOn, enabled)) handleFuseClick();
        }

        y += rowH + 5;
        rowLabelInfo(ui, "next.hz.info", Rect{r.x + x0, y, lw, rowH}, "Refresh rate", "Headset Display Refresh Rate",
                     "Sets how many frames per second the headset displays. Pick a rate the game can hold steadily "
                     "without stuttering (80\xE2\x80\x93" "90 Hz suits heavier games; 120\xE2\x80\x93" "144 Hz suits lighter ones).\n---\n"
                     "Writes per-game preferredRefreshRate in SteamVR settings and restores your original value when "
                     "upscale is disabled. Takes effect on next game launch.");
        float hW = 416.0f;
        int hi = segmented(ui, "next.hz", Rect{r.x + x0 + lw, y + 2, hW, rowH - 4}, kHzOpts,
                           vrOk ? indexOf(kHzOptions, hz_) : -1, vrOk);
        if (hi >= 0) setHz(kHzOptions[hi]);
        ui.dl.textIn(ui.font, Rect{r.x + x0 + lw + hW + 16, y, cw - hW - 16, rowH}, kSmall, t.faint,
                     targetOverriddenByFuse ? "1-Pass Direct \xE2\x86\x92 Lenses" : "2-Pass In-Layer target",
                     Align::Left, 0.15f);
    } else if (showFuseToggle) {
        y += rowH + 5;
        rowLabelInfo(ui, "live.compfuse.info", Rect{r.x + x0, y, lw, rowH}, "1-Pass Fuse", kFuseTipTitle, kFuseTipBody);
        Rect cfSw{r.x + x0 + lw, y + (rowH - 32) * 0.5f, 60, 32};
        if (toggle(ui, "live.compfuse", cfSw, compFuseOn, enabled)) handleFuseClick();
        ui.dl.textIn(ui.font, Rect{cfSw.right() + 12, y, 280, rowH}, kSmall, compFuseOn ? t.good : t.dim,
                     compFuseOn ? "Compositor 1-Pass (Default)" : "2-Pass In-Layer", Align::Left, 0.2f);
    }

    if (!g || !g->supported()) return;

    // Only show hardware/engine optimizations supported by this title's runtime!
    y += rowH + 5;
    ui.dl.rrect(Rect{r.x + x0, y, r.w - 2 * x0, 1}, 0.5f, withAlpha(t.strokeHi, 0.7f));
    y += 5;
    const float optH = 40;
    float innerW = r.w - 2 * x0;

    if (g->runtime == GameRuntime::LeptonAndroid) {
        rowLabelInfo(ui, "game.fdm.info", Rect{r.x + x0, y, lw, optH}, "Eye-track shading",
                     "Eye-Tracked Peripheral Shading",
                     "Renders full detail where your eyes look and lighter detail toward the edges to boost FPS "
                     "and reduce heat.\n---\n"
                     "Enables eye-tracked hardware Fragment Density Map shading in the Vulkan pipeline. Pairs well "
                     "with 1-Pass Fuse; takes effect on next game launch.");
        bool fdmOn = g->fdm || live_.getExtraInt("fdm", 0) != 0;
        Rect fdmSw{r.x + x0 + lw, y + (optH - 34) * 0.5f, 62, 34};
        if (toggle(ui, "game.fdm", fdmSw, fdmOn, !enableBusy_ && !launchBusy_)) {
            setFdm(!fdmOn);
        }
        ui.dl.textIn(ui.font, Rect{fdmSw.right() + 12, y, 280, optH}, kSmall, fdmOn ? t.good : t.dim,
                     fdmOn ? "On (Sharp Where You Look)" : "Off (Full Screen)", Align::Left, 0.2f);
        return;
    }

    static const char* kSceneVrsTipTitle = "Eye-Tracked Scene VRS";
    static const char* kSceneVrsTipBody =
        "Lowers shading cost outside your gaze during 3D scene rendering to boost FPS while keeping where you "
        "look at full detail.\n---\n"
        "Injects eye-tracked variable-rate shading (2x2 Balanced or 4x4 Performance in periphery, 1x1 at gaze) "
        "into 3D depth passes. Automatically steps aside if the game already uses built-in VRS.";
    int sceneVrsSel = std::max(0, std::min(2, live_.getExtraInt("scenevrs", 0)));

    static const char* kAffinityTipTitle = "Game Thread CPU Priority";
    static const char* kAffinityTipBody =
        "Keeps the game's main threads on fast CPU cores away from background wireless tasks to reduce frame-time "
        "stutters.\n---\n"
        "Applies a launch-time CPU core mask (cores 2\xE2\x80\x93" "7) and balances main/render worker threads away "
        "from background system daemons. Takes effect on next game launch.";

    if (!g->supportsBoostCfg) {
        float leftW = 282.0f;
        float ax = r.x + x0;
        rowLabelInfo(ui, "game.affinity.info", Rect{ax, y, leftW - 70.0f, optH}, "CPU affinity",
                     kAffinityTipTitle, kAffinityTipBody);
        bool affOn = g->cpuAffinity;
        Rect affSw{ax + leftW - 62, y + (optH - 34) * 0.5f, 62, 34};
        ui.dl.textIn(ui.font, Rect{ax + 150, y, affSw.x - (ax + 150) - 8, optH}, kSmall,
                     affOn ? t.good : t.faint, affOn ? "On" : "Off", Align::Right, 0.2f);
        if (toggle(ui, "game.affinity", affSw, affOn, !enableBusy_ && !launchBusy_)) {
            setCpuAffinity(!affOn);
        }

        float divX = ax + leftW + 12;
        ui.dl.rrect(Rect{divX - 0.5f, y + 8, 1, optH - 16}, 0.5f, withAlpha(t.stroke, 0.8f));

        float bx = divX + 12;
        float rightW = (r.x + x0 + innerW) - bx;
        rowLabelInfo(ui, "game.scenevrs.info", Rect{bx, y, 132.0f, optH}, "Scene VRS",
                     kSceneVrsTipTitle, kSceneVrsTipBody);
        float vrsTw = ui.font.measure("Scene VRS", kBody);
        float segX = bx + vrsTw + 42.0f;
        Rect vrsSeg{segX, y + 3, (bx + rightW) - segX, optH - 6};
        int vi = segmented(ui, "game.scenevrs", vrsSeg, {"Off", "2x2 Bal", "4x4 Perf"}, sceneVrsSel,
                           !enableBusy_ && !launchBusy_);
        if (vi >= 0) setSceneVrs(vi);
        return;
    }

    float leftW = 282.0f;
    float ax = r.x + x0;
    rowLabelInfo(ui, "game.affinity.info", Rect{ax, y, leftW - 70.0f, optH}, "CPU affinity",
                 kAffinityTipTitle, kAffinityTipBody);
    bool affOn = g->cpuAffinity;
    Rect affSw{ax + leftW - 62, y + (optH - 34) * 0.5f, 62, 34};
    ui.dl.textIn(ui.font, Rect{ax + 150, y, affSw.x - (ax + 150) - 8, optH}, kSmall,
                 affOn ? t.good : t.faint, affOn ? "On" : "Off", Align::Right, 0.2f);
    if (toggle(ui, "game.affinity", affSw, affOn, !enableBusy_ && !launchBusy_)) {
        setCpuAffinity(!affOn);
    }

    float divX = ax + leftW + 12;
    ui.dl.rrect(Rect{divX - 0.5f, y + 8, 1, optH - 16}, 0.5f, withAlpha(t.stroke, 0.8f));

    float bx = divX + 12;
    float rightW = (r.x + x0 + innerW) - bx;
    const bool isBeatSaberBoost = (g->appid == kBeatSaberAppId);
    rowLabelInfo(ui, "game.boost.info", Rect{bx, y, 100.0f, optH}, "Boost",
                 isBeatSaberBoost ? "Beat Saber Config Boost" : "Source Engine Graphics Boost",
                 isBeatSaberBoost
                     ? "Optional Beat Saber config boost that locks 1.0x in-game scale, turns off heavy floor mirror "
                       "reflections, and sets MSAA (Off for Perf/Balanced, 2x for Qual).\n---\n"
                       "Updates Beat Saber's settings.ini with a reversible backup and adds --customSettings on launch. "
                       "Turning Boost Off restores your original Beat Saber settings."
                     : "Optional graphics presets for Source VR mods that trim heavy water reflections and distant clutter "
                       "for smoother FPS.\n---\n"
                       "Writes reversible cvars via sf_vr_boost.cfg (Off leaves game files untouched; Perf/Bal/Qual scale "
                       "water reflections and detail distance). Automatically restored when turned off.");
    float bstTw = ui.font.measure("Boost", kBody);
    int bstSel = isBeatSaberBoost
                     ? (g->boostPreset == GameBoostPreset::Off ? 0 : (g->boostPreset == GameBoostPreset::Perf ? 1 : 2))
                     : static_cast<int>(g->boostPreset);
    float segX = bx + bstTw + 42.0f;
    Rect bstSeg{segX, y + 3, (bx + rightW) - segX, optH - 6};
    std::vector<std::string> boostOpts = isBeatSaberBoost
                                             ? std::vector<std::string>{"Off", "Perf", "Qual"}
                                             : std::vector<std::string>{"Off", "Perf", "Bal", "Qual"};
    int bi = segmented(ui, "game.boost", bstSeg, boostOpts, bstSel, !enableBusy_ && !launchBusy_);
    if (bi >= 0) {
        GameBoostPreset targetPreset = isBeatSaberBoost
                                           ? (bi == 0 ? GameBoostPreset::Off
                                                      : (bi == 1 ? GameBoostPreset::Perf : GameBoostPreset::Quality))
                                           : static_cast<GameBoostPreset>(bi);
        setGameBoostPreset(targetPreset);
    }

    y += optH + 5.0f;
    rowLabelInfo(ui, "game.scenevrs.info", Rect{r.x + x0, y, lw, optH}, "Scene VRS",
                 kSceneVrsTipTitle, kSceneVrsTipBody);
    Rect vrsSeg{r.x + x0 + lw, y + 3, std::min(380.0f, cw), optH - 6};
    int vi = segmented(ui, "game.scenevrs", vrsSeg, {"Off", "2x2 Bal", "4x4 Perf"}, sceneVrsSel,
                       !enableBusy_ && !launchBusy_);
    if (vi >= 0) setSceneVrs(vi);
}

void HudApp::drawToast(Ui& ui) {
    const Theme& t = ui.theme;
    double age = nowMs_ - status_.atMs;
    if (status_.text.empty() || age >= 6500.0) return;
    float alpha = age < 6000.0 ? 1.0f : 1.0f - static_cast<float>((age - 6000.0) / 500.0);
    float W = ui.dl.width();
    float tw = std::min(W - 200, ui.font.measure(status_.text, 18));
    Rect box{(W - tw - 64) * 0.5f, 18.0f, tw + 64, 48};
    Color c = status_.kind == StatusLine::Error ? t.bad : status_.kind == StatusLine::Ok ? t.good : t.accentHi;
    ui.dl.shadow(Rect{box.x, box.y + 6, box.w, box.h}, 24, 18, rgb(0x000000, 0.62f * alpha));
    ui.dl.rrect(box, 24, rgb(0x1C2733, 0.98f * alpha), rgb(0x141C25, 0.98f * alpha));
    ui.dl.stroke(box, 24, 1.5f, withAlpha(c, 0.75f * alpha));
    ui.dl.circle(box.x + 28, box.cy(), 6, withAlpha(c, alpha));
    ui.dl.textIn(ui.font, Rect{box.x + 44, box.y, tw + 4, box.h}, 18, withAlpha(t.text, alpha), status_.text, Align::Left, 0.1f);
}

void HudApp::drawTooltip(Ui& ui) {
    if (!tooltip_.show) return;
    const Theme& t = ui.theme;
    float W = ui.dl.width();
    const float w = 516.0f, pad = 20.0f, topLineH = 23.0f, techLineH = 21.0f;
    const std::string sep = "\n---\n";
    size_t sp = tooltip_.text.find(sep);
    std::string plainPart = (sp == std::string::npos) ? tooltip_.text : tooltip_.text.substr(0, sp);
    std::string techPart  = (sp == std::string::npos) ? std::string() : tooltip_.text.substr(sp + sep.size());

    float plainH = ui.dl.textWrapped(ui.font, Rect{0, 0, w - 2 * pad, 0}, 17.5f, t.text, plainPart, topLineH, false);
    float techH  = techPart.empty()
                       ? 0.0f
                       : ui.dl.textWrapped(ui.font, Rect{0, 0, w - 2 * pad, 0}, 15.5f, t.dim, techPart, techLineH, false);
    float divBlockH = techPart.empty() ? 0.0f : 21.0f;
    float h = pad + 26.0f + 8.0f + plainH + divBlockH + techH + pad;

    float x = std::max(16.0f, std::min(W - w - 16.0f, tooltip_.anchor.x));
    float y = tooltip_.anchor.y - h - 10.0f;
    if (y < 16.0f) y = tooltip_.anchor.bottom() + 10.0f;
    if (y + h > ui.dl.height() - 12.0f) y = std::max(12.0f, ui.dl.height() - 12.0f - h);

    Rect box{x, y, w, h};
    ui.dl.shadow(Rect{box.x, box.y + 8, box.w, box.h}, 16, 22, rgb(0x000000, 0.62f));
    ui.dl.rrect(box, 16, rgb(0x223142), rgb(0x17222E));
    ui.dl.stroke(box, 16, 1.5f, withAlpha(t.accentHi, 0.7f));
    ui.dl.textIn(ui.font, Rect{box.x + pad, box.y + pad - 2, w - 2 * pad, 26}, kBody, t.text, tooltip_.title, Align::Left, 0.4f);
    float curY = box.y + pad + 34.0f;
    ui.dl.textWrapped(ui.font, Rect{box.x + pad, curY, w - 2 * pad, plainH}, 17.5f, withAlpha(t.text, 0.94f),
                      plainPart, topLineH);
    if (!techPart.empty()) {
        curY += plainH + 10.0f;
        ui.dl.rrect(Rect{box.x + pad, curY, w - 2 * pad, 1.0f}, 0.5f, withAlpha(t.strokeHi, 0.85f));
        curY += 11.0f;
        ui.dl.textWrapped(ui.font, Rect{box.x + pad, curY, w - 2 * pad, techH}, 15.5f, withAlpha(t.dim, 0.96f),
                          techPart, techLineH);
    }
}

void HudApp::drawFlatPresets(Ui& ui, const Rect& r) {
    const Theme& t = ui.theme;
    std::vector<const FlatPreset*> presets = curatedFlatPresetsForApp(selected_);
    card(ui, r, "CURATED PRESETS", "Hardware-verified Theater settings");
    if (presets.empty()) return;
    bool lockedOff = isSelectedUpscalerOff();
    int active = matchingFlatPreset();
    int count = static_cast<int>(presets.size());
    const float gap = 12.0f;
    float w = (r.w - 36.0f - gap * static_cast<float>(count - 1)) / static_cast<float>(count);
    for (int i = 0; i < count; ++i) {
        const FlatPreset& p = *presets[static_cast<size_t>(i)];
        Rect c{r.x + 18.0f + (w + gap) * static_cast<float>(i), r.y + 38.0f, w, r.h - 48.0f};
        std::string id = strfmt("flat.preset.%d", i);
        Ui::Hit h = ui.interact(id, c);
        float hv = ui.anim(id + "#hover", (!lockedOff && h.hovered) ? 1.0f : 0.0f);
        bool on = (!lockedOff && i == active);
        float k = ui.anim(id + "#on", on ? 1.0f : 0.0f, 14.0f);
        ui.dl.shadow(Rect{c.x, c.y + 3.0f + 2.0f * hv, c.w, c.h}, 14.0f, 6.0f + 6.0f * hv, rgb(0x000000, 0.30f + 0.15f * hv));
        ui.dl.rrect(c, 14.0f, lerp(lerp(t.panelHi, rgb(0x26323F), hv), t.accentDeep, 0.55f * k),
                    lerp(lerp(t.well, t.panel, hv), rgb(0x0E2236), 0.6f * k));
        ui.dl.stroke(c, 14.0f, on ? 2.0f : 1.0f, on ? t.accentHi : lerp(t.stroke, t.strokeHi, hv));
        std::string tierName = p.name ? p.name : "";
        Color accent = lockedOff ? t.faint
                     : (tierName == "Performance" ? t.good
                                                  : (tierName == "Balanced" ? t.accentHi : t.warn));
        if (on) {
            float ccx = c.right() - 20.0f, ccy = c.y + 18.0f;
            ui.dl.circle(ccx, ccy, 10.0f, t.accent);
            ui.dl.line(ccx - 4.5f, ccy, ccx - 1.0f, ccy + 3.5f, 2.4f, rgb(0xFFFFFF));
            ui.dl.line(ccx - 1.0f, ccy + 3.5f, ccx + 5.0f, ccy - 3.5f, 2.4f, rgb(0xFFFFFF));
        }
        ui.dl.textIn(ui.font, Rect{c.x + 14.0f, c.y + 4.0f, c.w - 46.0f, 19.0f}, kSmall, accent, p.caption, Align::Left, 0.45f);
        ui.dl.textIn(ui.font, Rect{c.x + 14.0f, c.y + 23.0f, c.w - 22.0f, 23.0f}, kBody, lockedOff ? t.dim : t.text, p.name, Align::Left, 0.4f);
        ui.dl.textIn(ui.font, Rect{c.x + 14.0f, c.y + 45.0f, c.w - 22.0f, 17.0f}, 15.0f, lockedOff ? t.faint : t.dim, p.detail, Align::Left);
        if (h.clicked) applyFlatPreset(i);
    }
}

void HudApp::drawFlatTheaterPanel(Ui& ui, const Rect& r) {
    const Theme& t = ui.theme;
    const GameInfo* g = selectedGame();
    if (!g) return;

    const float gap = 10.0f;
    const float lw = 192.0f, x0 = 22.0f, rowH = 44.0f, rowGap = 8.0f;
    const bool hasPresets = !curatedFlatPresetsForApp(g->appid).empty();
    const float presetsH = hasPresets ? 110.0f : 0.0f;
    // Card 1: Upscale mode + Scene VRS + Foveal size + [divider] + (Eye track | Eye-track debug)
    const float liveCardH = 40.0f + rowH * 3.0f + rowGap * 2.0f + 18.0f + rowH + 12.0f;  // 268 px
    // Card 2: Window res + FPS limit + [divider] + CPU affinity
    const float perfCardH = 40.0f + rowH * 2.0f + rowGap + 18.0f + rowH + 12.0f;          // 210 px
    const float contentH = (hasPresets ? (presetsH + gap) : 0.0f) + liveCardH + gap + perfCardH;
    const float maxScroll = std::max(0.0f, contentH - r.h);

    float cardY = r.y;
    if (maxScroll > 0.0f) {
        float delta = ui.scrollFor("right.scroll", r);
        rightScrollTarget_ = std::max(0.0, std::min(static_cast<double>(maxScroll), rightScrollTarget_ + delta));
        rightScroll_ = ui.dragScrolling("right.scroll")
                           ? ui.animSnap("right.scrollAnim", static_cast<float>(rightScrollTarget_))
                           : ui.anim("right.scrollAnim", static_cast<float>(rightScrollTarget_), 16.0f);
        cardY = r.y - static_cast<float>(rightScroll_);
    } else {
        rightScrollTarget_ = 0.0;
        rightScroll_ = 0.0;
    }
    ui.pushClip(Rect{r.x - 16.0f, r.y, r.w + 32.0f, r.h});

    if (hasPresets) {
        drawFlatPresets(ui, Rect{r.x, cardY, r.w, presetsH});
        cardY += presetsH + gap;
    }

    bool fresh = flatTelem_.valid && flatTelem_.ageSec < 5.0 && flatTelem_.appid == g->appid;
    std::string upSuffix = (flatLive_.upscale == SF_THEATER_UPSCALE_CRISP) ? " + Crisp"
                         : (flatLive_.upscale == SF_THEATER_UPSCALE_CALM)  ? " + SGSR 1"
                                                                            : "";
    std::string liveHint = "Applies instantly while playing";
    if (!g->enabled) {
        liveHint = "Off \xC2\xB7 100% stock game";
    } else if (fresh) {
        if (flatTelem_.applicationVrs) {
            liveHint = "Passthrough (game owns VRS)" + upSuffix;
        } else if (flatTelem_.reason == "gaze_unavailable_coarse" ||
                   flatTelem_.reason == "gaze_unavailable_1x1") {
            liveHint = "Coarse VRS \xC2\xB7 eye tracking unavailable";
        } else if (flatTelem_.swapW > 0 && flatTelem_.mapUploads > 0) {
            liveHint = strfmt("%u\xC3\x97%u @ %.0f FPS  \xC2\xB7  1x1 %.0f%% / 2x2 %.0f%%",
                              flatTelem_.swapW, flatTelem_.swapH, flatTelem_.presentFps,
                              flatTelem_.cov1x1 * 100.0, flatTelem_.cov2x2 * 100.0);
        } else {
            liveHint = "Eye-tracked VRS" + upSuffix + " active";
        }
    }

    // Section 1: Live Image, Upscaling & Eye-Tracking Controls
    Rect liveCard{r.x, cardY, r.w, liveCardH};
    card(ui, liveCard, "IMAGE & EYE TRACKING \xC2\xB7 LIVE", liveHint);

    float cw = liveCard.w - x0 - lw - 22.0f;
    float sw = cw - 110.0f;
    float y = liveCard.y + 40.0f;

    rowLabelInfo(ui, "flat.upscale.info", Rect{liveCard.x + x0, y, lw, rowH}, "Upscale mode",
                 "Theater Screen Upscaler",
                 "Sharpens the virtual cinema screen where your eyes are looking, especially helpful when running "
                 "the game at 720p.\n---\n"
                 "Runs inside SteamVR's Theater lens pass with zero extra render targets. Stock: SteamVR default. "
                 "SGSR 1: smooth edge-directed upscale for 3D games. Crisp: sharp vector reconstruction for UI and text.");
    static const std::vector<std::string> kFlatUpOpts = {"Stock", "SGSR 1", "Crisp"};
    int upIdx = (flatLive_.upscale <= 2u) ? static_cast<int>(flatLive_.upscale) : 0;
    float upSegW = 248.0f;
    int nu = segmented(ui, "flat.upscale", Rect{liveCard.x + x0 + lw, y + 2, upSegW, rowH - 4},
                       kFlatUpOpts, upIdx, true);
    if (nu >= 0) {
        SfFlatConfig c = flatLive_;
        c.upscale = static_cast<uint8_t>(nu);
        setFlatConfig(c);
    }
    float shSegW = 224.0f;
    Rect shSeg{liveCard.right() - 22.0f - shSegW, y + 2, shSegW, rowH - 4};
    rightLabelInfo(ui, "flat.sharp.info", Rect{shSeg.x - 138.0f, y, 128.0f, rowH}, "Sharp",
                   flatLive_.upscale != 0u ? t.dim : t.faint, "Theater Upscaler Sharpness",
                   "Picks how strongly the SGSR 1 or Crisp Theater upscaler sharpens edges inside your gaze.\n---\n"
                   "Selects Soft, Medium, or High edge gain inside the compositor pass. Disabled when Upscale mode is Stock.");
    int shIdx = (flatLive_.sharpTier <= 2u) ? static_cast<int>(flatLive_.sharpTier) : 1;
    int ns = segmented(ui, "flat.sharp", shSeg, {"Soft", "Med", "High"}, shIdx, flatLive_.upscale != 0u);
    if (ns >= 0) {
        SfFlatConfig c = flatLive_;
        c.sharpTier = static_cast<uint8_t>(ns);
        setFlatConfig(c);
    }

    y += rowH + rowGap;
    rowLabelInfo(ui, "flat.quality.info", Rect{liveCard.x + x0, y, lw, rowH}, "Scene VRS",
                 "Peripheral Shading Quality",
                 "Lowers 3D shading work outside where your eyes look on the Theater screen to boost FPS and save battery.\n---\n"
                 "Balanced (2x2) shades peripheral geometry at 2x2 while keeping 1x1 at your gaze. Perf (4x4) uses "
                 "coarser outer corners for maximum savings. Observe Only records pass stats without changing rendering.");
    static const std::vector<std::string> kFlatQualOpts = {"Balanced (2x2)", "Perf (4x4 Exp)", "Observe Only"};
    int qIdx = (flatLive_.mode == SF_FLAT_MODE_OBSERVE) ? 2 : (flatLive_.maxFragment >= 4u ? 1 : 0);
    int nq = segmented(ui, "flat.quality", Rect{liveCard.x + x0 + lw, y + 2, std::min(500.0f, cw), rowH - 4},
                       kFlatQualOpts, qIdx, true);
    if (nq >= 0) {
        SfFlatConfig c = flatLive_;
        c.enabled = true;
        if (nq == 2) {
            c.mode = SF_FLAT_MODE_OBSERVE;
        } else {
            c.mode = c.eyetrack ? SF_FLAT_MODE_THEATER_VRS : SF_FLAT_MODE_FIXED;
            c.maxFragment = (nq == 1) ? 4u : 2u;
        }
        setFlatConfig(c);
    }

    y += rowH + rowGap;
    rowLabelInfo(ui, "flat.fovea.info", Rect{liveCard.x + x0, y, lw, rowH}, "Focus size",
                 "Eye-Focus Area Size",
                 "Controls how wide the sharp focus area around your eyes is on the Theater screen. Raise it if "
                 "nearby edges look soft; lower it for extra FPS.\n---\n"
                 "Half-angle radius (in degrees from your gaze ray) kept at full 1x1 shading and sharp upscaling "
                 "(13\xC2\xB0 suits most games). Applies instantly.");
    double fovDeg = flatLive_.foveaDeg;
    bool rel = false;
    if (slider(ui, "flat.fovea", Rect{liveCard.x + x0 + lw, y, sw, rowH}, fovDeg, 4.0, 22.0, 1.0, true, rel) || rel) {
        SfFlatConfig c = flatLive_;
        c.foveaDeg = static_cast<float>(fovDeg);
        c.midDeg = std::max(c.midDeg, c.foveaDeg + 10.0f);
        if (rel) setFlatConfig(c);
        else flatLive_ = c;
    }
    ui.dl.textIn(ui.font, Rect{liveCard.x + x0 + lw + sw, y, 110.0f, rowH}, 20, t.text,
                 strfmt("%.0f\xC2\xB0", static_cast<double>(flatLive_.foveaDeg)), Align::Right, 0.4f);

    // Horizontal spacer before Eye track + Eye-track debug lane
    y += rowH + 9.0f;
    ui.dl.rrect(Rect{liveCard.x + x0, y, liveCard.w - 2.0f * x0, 1.0f}, 0.5f, withAlpha(t.strokeHi, 0.75f));
    y += 9.0f;

    rowLabelInfo(ui, "flat.eyetrack.info", Rect{liveCard.x + x0, y, lw, rowH}, "Eye track",
                 "Eye-Tracked Screen Focus",
                 "Moves the sharpest area across the virtual TV screen to follow where your eyes look.\n---\n"
                 "Maps 3D eye gaze onto the Theater screen in real time, and automatically lowers screen shading "
                 "when you glance away from the TV.");
    bool etOn = flatLive_.eyetrack;
    Rect etSw{liveCard.x + x0 + lw, y + (rowH - 32.0f) * 0.5f, 60.0f, 32.0f};
    if (toggle(ui, "flat.eyetrack", etSw, etOn, true)) {
        SfFlatConfig c = flatLive_;
        c.eyetrack = !etOn;
        if (c.mode != SF_FLAT_MODE_OBSERVE) {
            c.mode = c.eyetrack ? SF_FLAT_MODE_THEATER_VRS : SF_FLAT_MODE_FIXED;
        }
        setFlatConfig(c);
    }
    ui.dl.textIn(ui.font, Rect{etSw.right() + 12.0f, y, 164.0f, rowH}, kSmall, etOn ? t.good : t.warn,
                 etOn ? "Dynamic Gaze" : "Fixed Center", Align::Left, 0.2f);

    float flatEtDivX = etSw.right() + 184.0f;
    ui.dl.rrect(Rect{flatEtDivX - 0.5f, y + 8.0f, 1.0f, rowH - 16.0f}, 0.5f, withAlpha(t.stroke, 0.8f));

    bool dbgOn = flatLive_.debug;
    Rect dbgSw{liveCard.right() - 22.0f - 60.0f, y + (rowH - 32.0f) * 0.5f, 60.0f, 32.0f};
    rightLabelInfo(ui, "flat.debug.info", Rect{dbgSw.x - 210.0f, y, 198.0f, rowH}, "Eye-track debug",
                   dbgOn ? t.accentHi : t.dim, "Eye-Track Debug Circle",
                   "Draws a visible ring on the Theater screen showing the exact spot following your eyes.\n---\n"
                   "Renders a live cyan circle (amber if eye tracking is unavailable) over the presented game frame. "
                   "Applies instantly.");
    if (toggle(ui, "flat.debug", dbgSw, dbgOn, true)) {
        SfFlatConfig c = flatLive_;
        c.debug = !dbgOn;
        setFlatConfig(c);
    }

    // Section 2: Window Resolution, Frame Rate Cap, & Launch Optimizations
    Rect perfCard{r.x, liveCard.bottom() + gap, r.w, perfCardH};
    card(ui, perfCard, "WINDOW & PERFORMANCE", "Window res & CPU affinity on next launch \xC2\xB7 FPS limit live");
    float py = perfCard.y + 40.0f;

    rowLabelInfo(ui, "flat.res.info", Rect{perfCard.x + x0, py, lw, rowH}, "Window res",
                 "Theater Game Window Resolution",
                 "Sets the resolution the flat game renders its window at. Pick 720p + an Upscaler above for much "
                 "higher FPS, or 1080p / 1440p for native-sharp menus and text.\n---\n"
                 "Sets Steam's per-game display resolution override (720p Default, 1920x1080, or 2560x1440) and "
                 "restores your original setting when upscale is turned off. Takes effect on next game launch.");
    static const std::vector<std::string> kFlatResLabels = {"720p (Perf)", "1080p (Cinema)", "1440p (SSAA)"};
    static const char* const kFlatResValues[] = {"Default", "1920x1080", "2560x1440"};
    int resIdx = (g->flatRes == "Default") ? 0 : (g->flatRes == "2560x1440" ? 2 : 1);
    int nr = segmented(ui, "flat.res", Rect{perfCard.x + x0 + lw, py + 2, std::min(500.0f, cw), rowH - 4},
                       kFlatResLabels, resIdx, !enableBusy_);
    if (nr >= 0) {
        setFlatResolution(kFlatResValues[nr]);
    }

    py += rowH + rowGap;
    rowLabelInfo(ui, "flat.fps_limit.info", Rect{perfCard.x + x0, py, lw, rowH}, "FPS limit",
                 "Theater Game Frame Rate Cap",
                 "Caps the game's frame rate (for example 60 or 40 FPS) to save battery and fan noise while head "
                 "tracking stays completely smooth. Drag all the way right for Off.\n---\n"
                 "Paces Vulkan frame presentation independently of the headset's 120 Hz Theater refresh rate. "
                 "Applies instantly without restarting the game.");
    double fpsSliderVal = (flatLive_.fpsLimit >= 30u && flatLive_.fpsLimit <= 120u)
                              ? static_cast<double>(((flatLive_.fpsLimit + 5u) / 10u) * 10u)
                              : 130.0;
    bool relFps = false;
    if (slider(ui, "flat.fps_limit", Rect{perfCard.x + x0 + lw, py, sw, rowH},
               fpsSliderVal, 30.0, 130.0, 10.0, true, relFps) || relFps) {
        int snapped = static_cast<int>(std::lround(fpsSliderVal / 10.0)) * 10;
        SfFlatConfig c = flatLive_;
        c.fpsLimit = (snapped >= 130 || snapped < 30) ? 0u : static_cast<uint32_t>(snapped);
        if (relFps) setFlatConfig(c);
        else flatLive_ = c;
    }
    std::string fpsCapLbl = (flatLive_.fpsLimit >= 15u) ? strfmt("%u FPS", flatLive_.fpsLimit) : std::string("Off");
    Color fpsCapCol = (flatLive_.fpsLimit >= 15u) ? t.accentHi : t.dim;
    ui.dl.textIn(ui.font, Rect{perfCard.x + x0 + lw + sw, py, 110.0f, rowH}, 20, fpsCapCol,
                 fpsCapLbl, Align::Right, 0.35f);

    // Horizontal spacer before launch-time CPU affinity
    py += rowH + 9.0f;
    ui.dl.rrect(Rect{perfCard.x + x0, py, perfCard.w - 2.0f * x0, 1.0f}, 0.5f, withAlpha(t.strokeHi, 0.75f));
    py += 9.0f;

    rowLabelInfo(ui, "game.affinity.info", Rect{perfCard.x + x0, py, lw, rowH}, "CPU affinity",
                 "Game Thread CPU Priority",
                 "Keeps the game's threads off background housekeeping CPU cores if you notice audio or frame hitches.\n---\n"
                 "Applies a launch-time CPU core mask (cores 2\xE2\x80\x93" "7) on next game launch (off by default for flat games).");
    Rect affSw{perfCard.x + x0 + lw, py + (rowH - 32.0f) * 0.5f, 60.0f, 32.0f};
    if (toggle(ui, "game.affinity", affSw, g->cpuAffinity, !enableBusy_ && !launchBusy_)) {
        setCpuAffinity(!g->cpuAffinity);
    }
    std::string affSub = g->cpuAffinity ? "On (Cores 2\xE2\x80\x93" "7 on launch)" : "Off (Default)";
    if (fresh && flatTelem_.renderingInstances > 0) {
        affSub += strfmt("  \xC2\xB7  %llu/%llu passes (%.1f ms gaze)",
                         static_cast<unsigned long long>(flatTelem_.selectedInstances),
                         static_cast<unsigned long long>(flatTelem_.renderingInstances),
                         flatTelem_.gazeAgeMs);
    }
    ui.dl.textIn(ui.font, Rect{affSw.right() + 12.0f, py, perfCard.right() - 22.0f - (affSw.right() + 12.0f), rowH},
                 kSmall, g->cpuAffinity ? t.good : t.dim, affSub, Align::Left, 0.2f);

    ui.popClip();
    if (maxScroll > 0.0f) {
        float barH = std::max(40.0f, r.h * r.h / contentH);
        float by = r.y + (r.h - barH) * static_cast<float>(rightScroll_ / maxScroll);
        ui.dl.rrect(Rect{ui.dl.width() - 13.0f, by, 4.0f, barH}, 2.0f, withAlpha(t.strokeHi, 0.9f));
    }
}

void HudApp::drawSettingsPage(Ui& ui, const Rect& r) {
    const Theme& t = ui.theme;
    const float gap = 8.0f;

    // 1. Top title card
    Rect topCard{r.x, r.y, r.w, 72.0f};
    card(ui, topCard, "", "");
    ui.dl.textIn(ui.font, Rect{topCard.x + 22.0f, topCard.y + 8.0f, topCard.w - 210.0f, 32.0f},
                 kTitle, t.text, "App Settings", Align::Left, 0.45f);
    std::string buildSub = isGithubReleaseInstall()
                               ? ("GitHub Release (" + effectiveInstalledTag() + ")")
                               : ("Local Developer Build (" + appVersion + ")");
    if (!footerInfo.empty()) buildSub += "  \xC2\xB7  " + footerInfo;
    ui.dl.textIn(ui.font, Rect{topCard.x + 22.0f, topCard.y + 42.0f, topCard.w - 210.0f, 20.0f},
                 kSmall, t.dim, buildSub, Align::Left);
    Rect backBtn{topCard.right() - 178.0f, topCard.y + 14.0f, 158.0f, 44.0f};
    if (button(ui, "settings.close", backBtn, "Back to Games", false)) {
        settingsOpen_ = false;
    }

    // 2. Daemon & Startup Lifecycle card
    Rect daemonCard{r.x, topCard.bottom() + gap, r.w, 184.0f};
    card(ui, daemonCard, "DAEMON & STARTUP", "System boot & background service control");
    const float lw = 186.0f, x0 = 22.0f, rowH = 42.0f;
    float y = daemonCard.y + 40.0f;

    rowLabelInfo(ui, "settings.autostart.info", Rect{daemonCard.x + x0, y, lw, rowH}, "Start on boot",
                 "Start Automatically on Boot",
                 "Starts the Upscaler dashboard icon and eye-tracking helper automatically whenever your headset turns on.\n---\n"
                 "Enables or disables the user systemd service (sf-vr-hud.service) and SteamVR's dashboard auto-launch flag.");
    Rect autoSw{daemonCard.x + x0 + lw, y + (rowH - 32.0f) * 0.5f, 60.0f, 32.0f};
    if (toggle(ui, "settings.autostart", autoSw, autoStart_, !autoStartBusy_)) {
        setAutoStart(!autoStart_);
    }
    ui.dl.textIn(ui.font, Rect{autoSw.right() + 14.0f, y, daemonCard.w - x0 - lw - 96.0f, rowH}, kSmall,
                 autoStart_ ? t.good : t.dim,
                 autoStart_ ? "Enabled (launches automatically with SteamOS / SteamVR)"
                            : "Disabled (stays off on boot until started manually)",
                 Align::Left, 0.2f);

    y += rowH + 10.0f;
    ui.dl.rrect(Rect{daemonCard.x + x0, y, daemonCard.w - 2.0f * x0, 1.0f}, 0.5f, withAlpha(t.strokeHi, 0.7f));
    y += 10.0f;

    rowLabelInfo(ui, "settings.unload.info", Rect{daemonCard.x + x0, y, lw, rowH}, "Unload app",
                 "Close & Pause Background Helper",
                 "Closes this dashboard window and pauses the background helper right now without changing any of your "
                 "saved game settings.\n---\n"
                 "Stops sf_vr_hud cleanly while leaving per-game profiles intact. Launch 'SRL' from the Desktop Apps "
                 "menu anytime to reopen it.");
    ui.dl.textIn(ui.font, Rect{daemonCard.x + x0 + lw, y + 1.0f, daemonCard.w - x0 - lw - 210.0f, 42.0f}, kSmall, t.dim,
                 "Stops daemon now (settings kept). Start again via 'SRL' in Apps.", Align::Left);
    Rect unloadBtn{daemonCard.right() - 190.0f, y + 1.0f, 168.0f, 42.0f};
    if (button(ui, "settings.unload", unloadBtn, "Unload App", false, !unloadRequested_)) {
        unloadApp();
    }

    // 3. Opt-in Privacy-Scrubbed Bug Report & Telemetry Collector card
    Rect bugCard{r.x, daemonCard.bottom() + gap, r.w, 130.0f};
    card(ui, bugCard, "DIAGNOSTICS & BUG REPORT", "Privacy-scrubbed \xC2\xB7 5 min limit \xC2\xB7 saved to Downloads");
    const float bugLw = 232.0f;
    float by = bugCard.y + 40.0f;
    rowLabelInfo(ui, "settings.bugreport.info", Rect{bugCard.x + x0, by, bugLw, rowH}, "Collect bug report data",
                 "Collect Bug Report Data",
                 "Records up to 5 minutes of performance stats and diagnostic logs into a .zip file in your Downloads "
                 "folder so you can easily share it when reporting a problem. Personal details like your Steam ID and "
                 "account name are automatically removed.\n---\n"
                 "Captures SRL configs, SteamVR/OpenXR/game logs, systemd journals, crash stack traces, and 1 Hz hardware "
                 "telemetry while scrubbing SteamID64, AccountID, usernames, IPs, MACs, serials, and tokens. Auto-stops "
                 "after 5 minutes, self-recovers interrupted sessions on crash, and always starts Off on boot.");

    std::string bugLine1, bugLine2;
    Color bugCol1 = t.dim;
    if (bugReportBusy_) {
        bugLine1 = "Packaging & scrubbing bug report into Downloads\xE2\x80\xA6";
        bugLine2 = "Redacting Steam IDs, account names, IPs, serials & tokens";
        bugCol1 = t.accentHi;
        ui.requestFrame();
    } else if (bugReportActive_) {
        int remSec = static_cast<int>(std::ceil(bugReportRemainingSec(nowMs_)));
        int mm = remSec / 60, ss = remSec % 60;
        bugLine1 = strfmt("Recording\xE2\x80\xA6 %02d:%02d left (auto-stops at 5:00)", mm, ss);
        bugLine2 = "Reproduce the issue now \xC2\xB7 crash-safe recovery armed";
        bugCol1 = t.good;
        ui.requestFrame();
    } else if (!bugReportError_.empty()) {
        bugLine1 = "Report error: " + bugReportError_;
        bugLine2 = "Off \xC2\xB7 Click Start to try again";
        bugCol1 = t.warn;
    } else if (!lastBugReportZip_.empty()) {
        bugLine1 = (lastBugReportRecovered_ ? "Recovered: Downloads/" : "Saved: Downloads/") +
                   baseName(lastBugReportZip_);
        bugLine2 = strfmt("Off \xC2\xB7 %.1f KB ZIP \xC2\xB7 Steam IDs & personal data scrubbed",
                          static_cast<double>(lastBugReportBytes_) / 1024.0);
        bugCol1 = t.good;
    } else {
        bugLine1 = "Off \xC2\xB7 Click Start, reproduce the issue, then Stop & Save";
        bugLine2 = "Saves a scrubbed .zip to Frame's Downloads folder (always Off on boot)";
        bugCol1 = t.dim;
    }

    const float bugInfoX = bugCard.x + x0 + bugLw + 8.0f;
    const float bugInfoW = bugCard.w - x0 - bugLw - 8.0f - 196.0f;
    ui.dl.textIn(ui.font, Rect{bugInfoX, by + 1.0f, bugInfoW, 24.0f}, kSmall, bugCol1, bugLine1, Align::Left, 0.2f);
    ui.dl.textIn(ui.font, Rect{bugInfoX, by + 26.0f, bugInfoW, 20.0f}, kCaps, t.faint, bugLine2, Align::Left);

    Rect bugBtn{bugCard.right() - 190.0f, by + 2.0f, 168.0f, 42.0f};
    std::string bugBtnLbl = bugReportBusy_ ? "Saving\xE2\x80\xA6" : (bugReportActive_ ? "Stop & Save" : "Start");
    if (button(ui, "settings.bugreport", bugBtn, bugBtnLbl, /*primary=*/bugReportActive_, !bugReportBusy_, bugReportBusy_)) {
        if (bugReportActive_) stopBugReport("manual_stop");
        else startBugReport();
    }

    // 4. GitHub Releases & Auto-Update card
    Rect updCard{r.x, bugCard.bottom() + gap, r.w, r.bottom() - (bugCard.bottom() + gap)};
    card(ui, updCard, "GITHUB UPDATES", githubRepo_);
    float uy = updCard.y + 38.0f;

    std::string statusHeadline;
    Color statusCol = t.text;
    switch (updateState_) {
        case UpdateState::Checking:
            statusHeadline = "Checking GitHub Releases for updates\xE2\x80\xA6";
            statusCol = t.accentHi;
            ui.requestFrame();
            break;
        case UpdateState::Available:
            statusHeadline = "New version available: " + latestRelease_.tagName +
                             "  (installed: " + effectiveInstalledTag() + ")";
            statusCol = t.good;
            break;
        case UpdateState::UpToDate:
            statusHeadline = isGithubReleaseInstall()
                                 ? ("Up to date \xC2\xB7 " + effectiveInstalledTag() + " is the latest release")
                                 : ("Latest GitHub release: " + latestRelease_.tagName + "  (running local dev build)");
            statusCol = t.good;
            break;
        case UpdateState::Installing:
            statusHeadline = "Downloading & verifying SHA-256 for " + latestRelease_.tagName + "\xE2\x80\xA6";
            statusCol = t.accentHi;
            ui.requestFrame();
            break;
        case UpdateState::InstalledRestarting:
            statusHeadline = "Installed " + latestRelease_.tagName + " \xE2\x80\x94 restarting HUD\xE2\x80\xA6";
            statusCol = t.good;
            break;
        case UpdateState::Error:
            statusHeadline = "Update error: " + updateError_;
            statusCol = t.warn;
            break;
        case UpdateState::Idle:
        default:
            statusHeadline = isGithubReleaseInstall()
                                 ? ("Installed GitHub release: " + effectiveInstalledTag())
                                 : "Local developer build (automatic startup update check runs on GitHub releases)";
            statusCol = t.dim;
            break;
    }
    ui.dl.textIn(ui.font, Rect{updCard.x + x0, uy, updCard.w - 2.0f * x0, 26.0f}, kBody, statusCol,
                 statusHeadline, Align::Left, 0.25f);

    uy += 32.0f;
    rowLabelInfo(ui, "settings.autoupdate.info", Rect{updCard.x + x0, uy, lw, rowH}, "Auto-update",
                 "Automatic Updates",
                 "Automatically installs new verified releases on startup when no game is running.\n---\n"
                 "Checks GitHub Releases on startup, verifies SHA-256 checksums, stages updated binaries atomically, "
                 "and restarts the HUD when idle.");
    Rect auSw{updCard.x + x0 + lw, uy + (rowH - 32.0f) * 0.5f, 60.0f, 32.0f};
    if (toggle(ui, "settings.autoupdate", auSw, autoUpdate_)) {
        setAutoUpdate(!autoUpdate_);
    }
    ui.dl.textIn(ui.font, Rect{auSw.right() + 14.0f, uy, updCard.w - x0 - lw - 96.0f, rowH}, kSmall,
                 autoUpdate_ ? t.good : t.dim,
                 autoUpdate_ ? "Automatically install verified GitHub releases on startup"
                             : "Check on startup and notify before installing",
                 Align::Left, 0.2f);

    uy += rowH + 10.0f;
    bool busyUpd = (updateState_ == UpdateState::Checking || updateState_ == UpdateState::Installing ||
                    updateState_ == UpdateState::InstalledRestarting);
    Rect checkBtn{updCard.x + x0, uy, 210.0f, 44.0f};
    if (button(ui, "settings.check_update", checkBtn,
               updateState_ == UpdateState::Checking ? "Checking\xE2\x80\xA6" : "Check for Updates",
               false, updater_ != nullptr && !busyUpd)) {
        checkForUpdates(/*startupAuto=*/false);
    }

    bool canInstall = (updater_ != nullptr && updateState_ == UpdateState::Available && !busyUpd);
    std::string installLbl = (updateState_ == UpdateState::Installing)
                                 ? "Installing\xE2\x80\xA6"
                                 : (canInstall ? ("Update to " + latestRelease_.tagName) : std::string("Up to Date"));
    Rect installBtn{checkBtn.right() + 14.0f, uy, 240.0f, 44.0f};
    if (button(ui, "settings.install_update", installBtn, installLbl, canInstall, canInstall)) {
        installAvailableUpdate();
    }
}

void HudApp::build(Ui& ui) {
    float W = ui.dl.width(), H = ui.dl.height();
    const float M = 16, gap = 10;
    tooltip_.show = false;
    drawBackground(ui);
    Rect header{M, M, W - 2 * M, 158};
    drawHeader(ui, header);
    float bodyY = header.bottom() + gap;
    float bodyBottom = H - M;
    Rect lib{M, bodyY, 372, bodyBottom - bodyY};
    drawLibrary(ui, lib);
    float rx = lib.right() + 14, rw = W - M - rx;
    if (settingsOpen_) {
        drawSettingsPage(ui, Rect{rx, bodyY, rw, bodyBottom - bodyY});
        drawToast(ui);
        drawTooltip(ui);
        return;
    }

    Rect gh{rx, bodyY, rw, 78};
    drawGameHeader(ui, gh);

    Rect col{rx, gh.bottom() + gap, rw, bodyBottom - (gh.bottom() + gap)};
    const GameInfo* selGame = selectedGame();
    if (selGame && usesFlatTheaterBroker(selGame->runtime)) {
        drawFlatTheaterPanel(ui, col);
        drawToast(ui);
        drawTooltip(ui);
        return;
    }

    // Right column scrolls when Advanced settings are expanded.
    const float presetsH = (selected_ != 0 && curatedPresetsForApp(selected_).empty()) ? 54.0f : 108.0f;
    float nextH = nextLaunchCardHeight();
    float liveH = liveCardHeight();
    float contentH = presetsH + gap + liveH + gap + nextH;
    float maxScroll = std::max(0.0f, contentH - col.h);
    float delta = ui.scrollFor("right.scroll", col);
    rightScrollTarget_ = std::max(0.0, std::min(static_cast<double>(maxScroll), rightScrollTarget_ + delta));
    if (revealAdvanced_) {
        float liveBottom = presetsH + gap + liveH;
        rightScrollTarget_ = std::max(0.0, std::min(static_cast<double>(maxScroll),
                                                    std::max(rightScrollTarget_, static_cast<double>(liveBottom - col.h + 8))));
        revealAdvanced_ = false;
    }
    rightScroll_ = ui.dragScrolling("right.scroll") ? ui.animSnap("right.scrollAnim", static_cast<float>(rightScrollTarget_))
                                                    : ui.anim("right.scrollAnim", static_cast<float>(rightScrollTarget_), 16.0f);
    ui.pushClip(Rect{col.x - 16, col.y, col.w + 32, col.h});
    float y = col.y - static_cast<float>(rightScroll_);
    drawPresets(ui, Rect{rx, y, rw, presetsH});
    y += presetsH + gap;
    drawLive(ui, Rect{rx, y, rw, liveH});
    y += liveH + gap;
    drawNextLaunch(ui, Rect{rx, y, rw, nextH});
    ui.popClip();
    if (maxScroll > 0) {
        float barH = std::max(40.0f, col.h * col.h / contentH);
        float by = col.y + (col.h - barH) * static_cast<float>(rightScroll_ / maxScroll);
        ui.dl.rrect(Rect{W - 13, by, 4, barH}, 2, withAlpha(ui.theme.strokeHi, 0.9f));
    }
    drawToast(ui);
    drawTooltip(ui);
}

bool restoreAllAppsToStock(const HudPaths& paths, SteamVrBridge* vr, LaunchOptionsClient* lo, std::string& report) {
    ProfilesDb db(paths.profilesJson());
    db.load();
    std::vector<GameInfo> games = discoverGames(paths, db);

    std::vector<uint32_t> allIds = db.recordedAppIds();
    for (const GameInfo& g : games) {
        if (std::find(allIds.begin(), allIds.end(), g.appid) == allIds.end()) {
            allIds.push_back(g.appid);
        }
    }

    std::map<uint32_t, std::string> liveOpts;
    std::string cefBatchErr;
    bool cefBatchOk = (lo != nullptr && !allIds.empty() && lo->getBatch(allIds, liveOpts, cefBatchErr));

    size_t restoredCount = 0;
    std::vector<std::string> notes;

    for (uint32_t appid : allIds) {
        const GameInfo* g = nullptr;
        for (const GameInfo& gi : games) {
            if (gi.appid == appid) {
                g = &gi;
                break;
            }
        }
        bool touched = false;

        // 1. Restore Steam LaunchOptions (via Steam CEF when running + localconfig.vdf disk fallback)
        std::string curLo;
        bool haveCurLo = false;
        if (cefBatchOk && liveOpts.find(appid) != liveOpts.end()) {
            curLo = liveOpts[appid];
            haveCurLo = true;
        } else if (lo) {
            std::string gErr;
            if (lo->get(appid, curLo, gErr)) haveCurLo = true;
        }
        std::string lastKnown = db.lastKnownLaunchOptions(appid);
        bool loModified = db.hasOrig(appid) ||
                          (haveCurLo && hasAnySrlLaunchMarker(curLo)) ||
                          hasAnySrlLaunchMarker(lastKnown);
        if (loModified) {
            std::string orig = db.hasOrig(appid) ? db.origLaunchOptions(appid)
                                                 : stripSrlLaunchOptions(haveCurLo ? curLo : lastKnown);
            if (hasAnySrlLaunchMarker(orig)) orig = stripSrlLaunchOptions(orig);
            bool setCef = false;
            if (lo) {
                std::string verified, sErr;
                setCef = lo->set(appid, orig, verified, sErr);
            }
            bool setDisk = false;
            if (!setCef) {
                setDisk = restoreDiskLocalConfigLaunchOptions(paths, appid, orig);
            }
            db.recordDisabled(appid);
            if (setCef || setDisk) touched = true;
        }

        // 2. Restore SteamVR resolutionOverride / preferredRefreshRate / sharpeningOverride
        bool hadRes = false, hadHz = false, hadSharp = false;
        int origRes = 0, origHz = 0, origSharp = 0;
        if (db.getStockVideo(appid, hadRes, origRes, hadHz, origHz, &hadSharp, &origSharp)) {
            if (vr && vr->connected()) {
                std::string ignored;
                if (hadRes && origRes > 0) vr->setAppInt(appid, "resolutionOverride", origRes, ignored);
                else vr->removeAppKey(appid, "resolutionOverride", ignored);
                if (hadHz && origHz > 0) vr->setAppInt(appid, "preferredRefreshRate", origHz, ignored);
                else vr->removeAppKey(appid, "preferredRefreshRate", ignored);
                if (hadSharp && origSharp > 0) vr->setAppInt(appid, "sharpeningOverride", origSharp, ignored);
                else vr->removeAppKey(appid, "sharpeningOverride", ignored);
            }
            // Always mirror to disk steamvr.vrsettings as well in case SteamVR is closing or offline
            restoreDiskSteamVrVideo(paths, appid, hadRes, origRes, hadHz, origHz, hadSharp, origSharp);
            db.clearStockVideo(appid);
            touched = true;
        }

        // 3. Remove Source Engine sf_vr_boost.cfg / hooks / dxsupport_override / custom VMTs & restore config.cfg
        if (g && !usesFlatTheaterBroker(g->runtime) && (g->supportsBoostCfg || !findSourceBoostCfgDir(g->installDir).empty())) {
            bool hadSrcLeftovers = !verifySourceInstallDirStock(g->installDir).empty();
            applyGameBoostPreset(g->installDir, GameBoostPreset::Off, nullptr);
            if (hadSrcLeftovers) touched = true;
        }
        db.setGameBoostPreset(appid, GameBoostPreset::Off);
        if (appid == kBeatSaberAppId) {
            std::string bsInstall = g ? g->installDir : std::string();
            bool hadBsLeftovers = !verifyBeatSaberSettingsStock(paths.steamRoot, bsInstall).empty();
            std::string activeExitBackup;
            if (vr && vr->connected() && vr->activeSceneAppId() == kBeatSaberAppId) {
                activeExitBackup = captureBeatSaberBackupText(paths.steamRoot, bsInstall);
                if (!activeExitBackup.empty()) {
                    writeFileAtomic(bsPendingExitRestorePath(paths), activeExitBackup, 0644, nullptr);
                }
            }
            applyBeatSaberSettings(paths.steamRoot, bsInstall, false, nullptr);
            if (hadBsLeftovers) touched = true;
        }

        // 3b. Revoke any flat theater session lease, live.ini, and Steam ResolutionOverride2 for this appid
        if (db.hasOrigFlatRes(appid)) {
            std::string origFlatRes = db.origFlatRes(appid);
            std::string verRes, rErr;
            bool setResCef = lo && lo->setResolutionOverride(appid, origFlatRes, verRes, rErr) &&
                             (verRes == origFlatRes || verRes.empty());
            bool setResDisk = false;
            if (!setResCef) setResDisk = restoreDiskLocalConfigFlatRes(paths, appid, origFlatRes);
            if (setResCef || setResDisk) db.clearOrigFlatRes(appid);
            touched = true;
        }
        if (isDir(paths.flatAppDirHost(appid))) {
            FlatSessionManager revoker;
            revoker.revokeApp(paths, appid);
            SfFlatConfig offCfg{};
            offCfg.enabled = false;
            offCfg.mode = SF_FLAT_MODE_OFF;
            writeFlatLiveConfig(paths, appid, offCfg, nullptr);
        }

        // 4. Reset live OS CPU thread affinity if this app is currently running
        if (vr && vr->connected() && vr->activeSceneAppId() == appid) {
            uint32_t pid = vr->activeScenePid();
            if (pid > 0) applyProcessThreadAffinity(pid, false);
        }

        if (touched) {
            ++restoredCount;
            notes.push_back(strfmt("  - Restored stock state for %s (%u)", g ? g->name.c_str() : "AppID", appid));
        }
    }

    revokeCompositorLease(paths);
    revokeTheaterCompositorLease(paths);
    db.save(nullptr);

    report = strfmt("Restored %zu game(s) to 100%% stock settings.\n", restoredCount);
    for (const std::string& n : notes) report += n + "\n";
    return true;
}

}  // namespace sfhud
