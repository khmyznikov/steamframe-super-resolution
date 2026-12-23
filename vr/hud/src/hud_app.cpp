#include "hud_app.h"

#include <algorithm>
#include <cmath>
#include <sys/stat.h>

#include "util.h"

namespace sfhud {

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

const std::vector<std::string> kModeOpts{"SGSR 1", "Crisp", "Catmull", "SGSR 2", "Pass"};
const std::vector<std::string> kAbOpts{"Off", "Split"};
const std::vector<std::string> kHzOpts{"72", "80", "90", "120 Hz"};

std::string baseMode(const std::string& mode) {
    if (mode == "sgsr1_split") return "sgsr1";
    if (mode == "crisp_split") return "crisp";
    if (mode == "sgsr2_split") return "sgsr2";
    if (mode == "fgpu_split") return "fgpu";
    return mode;
}

}  // namespace

HudApp::HudApp(HudPaths paths, SteamVrBridge* vr, LaunchOptionsClient* launchOptions, bool asyncJobs)
    : paths_(std::move(paths)), vr_(vr), lo_(launchOptions), db_(paths_.profilesJson()), jobs_(asyncJobs) {
    db_.load();
    live_ = readLiveConfig(paths_, 0, nullptr);
}

HudApp::~HudApp() {
    flushLive();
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
    std::vector<std::function<void()>> pending;
    {
        std::lock_guard<std::mutex> lk(resultsMu_);
        pending.swap(results_);
    }
    for (auto& fn : pending) fn();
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

void HudApp::refreshGames() {
    if (discovering_) return;
    discovering_ = true;
    HudPaths paths = paths_;
    ProfilesDb dbCopy = db_;
    LaunchOptionsClient* lo = lo_;
    post([this, paths, dbCopy, lo] {
        std::vector<GameInfo> found = discoverGames(paths, dbCopy);
        std::string cefErr;
        if (lo && !found.empty()) {
            std::vector<uint32_t> ids;
            for (const GameInfo& g : found)
                if (g.supported()) ids.push_back(g.appid);
            std::map<uint32_t, std::string> opts;
            if (lo->getBatch(ids, opts, cefErr)) {
                for (GameInfo& g : found) {
                    auto it = opts.find(g.appid);
                    if (it == opts.end()) continue;
                    g.launchOptions = it->second;
                    g.launchOptionsKnown = true;
                    g.enabled = launchOptionsEnabled(it->second);
                }
            }
        }
        postResult([this, found, cefErr] {
            games_ = found;
            discovering_ = false;
            discoveredOnce_ = true;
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
    selected_ = appid;
    live_ = readLiveConfig(paths_, appid, &liveFromAppFile_);
    targetPx_ = 3024;
    hz_ = 90;
    if (const GameInfo* g = selectedGame()) {
        targetPx_ = g->targetPx;
        hz_ = g->hz;
    }
    if (appid && vr_ && vr_->connected()) {
        int v = 0;
        if (vr_->getAppInt(appid, "resolutionOverride", v) && v > 0) targetPx_ = v;
        if (vr_->getAppInt(appid, "preferredRefreshRate", v) && v > 0) hz_ = v;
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
    refreshCompositorLease(nowMs_, true);
    setStatus(StatusLine::Ok, selected_ ? strfmt("Live \xE2\x86\x92 live_%u.ini (hot-reload \xE2\x89\xA4 250 ms)", selected_)
                                        : std::string("Live \xE2\x86\x92 live.ini (global default)"));
}

void HudApp::captureStockVideoIfNeeded(ProfilesDb& db, uint32_t appid) {
    if (!appid || db.hasStockVideo(appid)) return;
    int diskRes = 3024, diskHz = 90;
    bool hadRes = false, hadHz = false;
    readDiskSteamVrVideo(paths_, appid, diskRes, diskHz, &hadRes, &hadHz);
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
    }
    db.recordStockVideo(appid, hadRes, diskRes, hadHz, diskHz);
}

void HudApp::restoreStockVideoIfRecorded(ProfilesDb& db, uint32_t appid) {
    bool hadRes = false, hadHz = false;
    int origRes = 0, origHz = 0;
    if (!appid || !db.getStockVideo(appid, hadRes, origRes, hadHz, origHz)) return;
    if (vr_ && vr_->connected()) {
        std::string ignored;
        if (hadRes && origRes > 0) vr_->setAppInt(appid, "resolutionOverride", origRes, ignored);
        else vr_->removeAppKey(appid, "resolutionOverride", ignored);
        if (hadHz && origHz > 0) vr_->setAppInt(appid, "preferredRefreshRate", origHz, ignored);
        else vr_->removeAppKey(appid, "preferredRefreshRate", ignored);
    }
    db.clearStockVideo(appid);
}

void HudApp::setLive(const LiveConfig& c, bool final) {
    LiveConfig n = c;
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
    captureStockVideoIfNeeded(db_, selected_);
    db_.save(nullptr);
    std::string err = "SteamVR not connected";
    if (!vr_ || !vr_->connected() || !vr_->setAppInt(selected_, "resolutionOverride", px, err)) {
        setStatus(StatusLine::Error, "resolutionOverride not set: " + err);
        return;
    }
    targetPx_ = px;
    if (GameInfo* g = findGame(selected_)) g->targetPx = px;
    setStatus(StatusLine::Ok, strfmt("SteamVR steam.app.%u resolutionOverride=%d (next launch)", selected_, px));
}

void HudApp::setHz(int hz) {
    if (!selected_) {
        setStatus(StatusLine::Error, "Select a game to set its SteamVR preferredRefreshRate");
        return;
    }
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

void HudApp::applyPreset(int index) {
    if (index < 0 || index >= kPresetCount) return;
    const Preset& p = kPresets[index];
    setLive(presetLiveConfig(p, live_), true);
    bool liveOk = status_.kind != StatusLine::Error;
    std::string vrNote;
    if (selected_) {
        if (vr_ && vr_->connected()) {
            captureStockVideoIfNeeded(db_, selected_);
            db_.save(nullptr);
            std::string e1, e2;
            bool ok1 = vr_->setAppInt(selected_, "resolutionOverride", p.targetPx, e1);
            bool ok2 = vr_->setAppInt(selected_, "preferredRefreshRate", p.hz, e2);
            if (ok1) targetPx_ = p.targetPx;
            if (ok2) hz_ = p.hz;
            if (GameInfo* g = findGame(selected_)) {
                g->targetPx = targetPx_;
                g->hz = hz_;
            }
            vrNote = (ok1 && ok2) ? strfmt(" \xC2\xB7 SteamVR %d px @ %d Hz on next launch", p.targetPx, p.hz)
                                  : " \xC2\xB7 SteamVR settings failed: " + (ok1 ? e2 : e1);
        } else {
            vrNote = " \xC2\xB7 SteamVR offline: resolution/refresh not applied";
        }
    }
    if (liveOk) setStatus(vrNote.find("failed") == std::string::npos && vrNote.find("offline") == std::string::npos
                              ? StatusLine::Ok
                              : StatusLine::Error,
                          std::string("Preset \xE2\x80\x9C") + p.title + "\xE2\x80\x9D applied" + vrNote);
}

static std::string buildAppLaunchOpts(const HudPaths& paths, uint32_t appid, GameRuntime runtime,
                                      SfEngineProfile engineProfile, bool cpuAffinity, bool gameBoost,
                                      bool fdm, const LiveConfig& live) {
    bool enableVkOpt = (runtime == GameRuntime::OpenVrLegacy) &&
                       (live.getExtraInt("msrtss", 0) >= 2 ||
                        (engineProfile == SF_ENGINE_SOURCE_DXVK9 && live.getExtraInt("alphass", 1) != 0));
    bool enableFdm = (runtime == GameRuntime::LeptonAndroid) && (fdm || live.getExtraInt("fdm", 0) != 0);
    return buildLaunchOptions(paths, appid, runtime, cpuAffinity, gameBoost, enableVkOpt, engineProfile, enableFdm);
}

void HudApp::setEnabled(bool enable) {
    const GameInfo* g = selectedGame();
    if (!g || !g->supported() || enableBusy_) return;
    enableBusy_ = true;
    setStatus(StatusLine::Info, enable ? "Enabling VR layer\xE2\x80\xA6" : "Restoring stock Launch Options & SteamVR settings\xE2\x80\xA6");
    HudPaths paths = paths_;
    LiveConfig live = live_;
    uint32_t appid = g->appid;
    GameRuntime runtime = g->runtime;
    SfEngineProfile engProf = g->engineProfile;
    bool cpuAffinity = g->cpuAffinity;
    bool fdm = g->fdm;
    bool gameBoost = g->supportsBoostCfg && g->gameBoost;
    LaunchOptionsClient* lo = lo_;
    post([this, paths, live, appid, runtime, engProf, cpuAffinity, fdm, gameBoost, lo, enable] {
        std::string err, verified;
        bool ok = false;
        ProfilesDb db(paths.profilesJson());
        db.load();
        if (enable) {
            captureStockVideoIfNeeded(db, appid);
            StageResult st = ensureLayersStaged(paths);
            std::string newOpts = buildAppLaunchOpts(paths, appid, runtime, engProf, cpuAffinity, gameBoost, fdm, live);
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
                db.save(nullptr);
            }
            if (!ok) writeFileAtomic(joinPath(paths.sharedHost(), strfmt("launch_options_%u.txt", appid)), newOpts + "\n", 0644);
        } else {
            std::string orig = db.origLaunchOptions(appid);
            if (!lo) {
                err = "Steam CEF client unavailable";
            } else if (lo->set(appid, orig, verified, err)) {
                ok = true;
                db.recordDisabled(appid);
                restoreStockVideoIfRecorded(db, appid);
                db.save(nullptr);
            }
        }
        postResult([this, ok, err, verified, appid, enable] {
            enableBusy_ = false;
            db_.load();
            if (!ok) {
                setStatus(StatusLine::Error, (enable ? "Enable failed: " : "Disable failed: ") + err);
                return;
            }
            if (GameInfo* game = findGame(appid)) {
                game->launchOptions = verified;
                game->launchOptionsKnown = true;
                game->enabled = launchOptionsEnabled(verified);
                if (!enable) {
                    readDiskSteamVrVideo(paths_, appid, game->targetPx, game->hz);
                    if (vr_ && vr_->connected()) {
                        int v = 0;
                        if (vr_->getAppInt(appid, "resolutionOverride", v) && v > 0) game->targetPx = v;
                        if (vr_->getAppInt(appid, "preferredRefreshRate", v) && v > 0) game->hz = v;
                    }
                    if (selected_ == appid) {
                        targetPx_ = game->targetPx;
                        hz_ = game->hz;
                    }
                }
            }
            refreshCompositorLease(nowMs_, true);
            setStatus(StatusLine::Ok, enable ? "Layer enabled \xC2\xB7 Launch Options set (takes effect on next game launch)"
                                             : "Layer disabled \xC2\xB7 original Launch Options & SteamVR settings restored");
        });
    });
}

void HudApp::setCpuAffinity(bool enable) {
    GameInfo* g = findGame(selected_);
    if (!g || g->runtime == GameRuntime::LeptonAndroid || enableBusy_) return;
    g->cpuAffinity = enable;
    db_.setCpuAffinity(g->appid, enable);
    db_.save(nullptr);

    LiveConfig c = live_;
    c.setExtra("affinity", enable ? "1" : "0");
    setLive(c, true);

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
            std::string newOpts = buildAppLaunchOpts(paths, appid, runtime, engProf, enable, gameBoost, fdm, liveSnap);
            if (lo->get(appid, cur, loErr) && lo->set(appid, newOpts, verified, loErr)) {
                db.recordEnabled(appid, cur, newOpts);
                db.setCpuAffinity(appid, enable);
                db.save(nullptr);
                updatedLo = true;
            }
        }
        bool liveApplied = false;
        if (layerEnabled && vr && vr->connected() && vr->activeSceneAppId() == appid) {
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

void HudApp::setGameBoost(bool enable) {
    setGameBoostPreset(enable ? GameBoostPreset::Balanced : GameBoostPreset::Off);
}

void HudApp::setGameBoostPreset(GameBoostPreset preset) {
    GameInfo* g = findGame(selected_);
    if (!g || !g->supportsBoostCfg || enableBusy_) return;
    enableBusy_ = true;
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
    post([this, paths, appid, installDir, runtime, engProf, layerEnabled, cpuAffinity, fdm, liveSnap, preset, enable, lo] {
        std::string err, verified;
        bool ok = applyGameBoostPreset(installDir, preset, &err);
        bool updatedLo = false;
        if (ok) {
            ProfilesDb db(paths.profilesJson());
            db.load();
            db.setGameBoostPreset(appid, preset);
            if (layerEnabled && lo) {
                std::string cur, loErr;
                std::string newOpts = buildAppLaunchOpts(paths, appid, runtime, engProf, cpuAffinity, enable, fdm, liveSnap);
                if (lo->get(appid, cur, loErr) && lo->set(appid, newOpts, verified, loErr)) {
                    db.recordEnabled(appid, cur, newOpts);
                    db.setGameBoostPreset(appid, preset);
                    updatedLo = true;
                }
            }
            db.save(nullptr);
        }
        postResult([this, appid, preset, enable, ok, err, updatedLo, verified] {
            enableBusy_ = false;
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
            if (enable) {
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
    if (!g || enableBusy_ || launchBusy_ || g->appid == activeAppId_) return;
    flushLive();
    launchBusy_ = true;
    setStatus(StatusLine::Info, "Launching " + g->name + "\xE2\x80\xA6");

    HudPaths paths = paths_;
    uint32_t appid = g->appid;
    std::string name = g->name;
    std::string installDir = g->installDir;
    GameRuntime runtime = g->runtime;
    SfEngineProfile engProf = g->engineProfile;
    bool layerEnabled = g->enabled;
    bool cpuAffinity = g->cpuAffinity;
    bool fdm = g->fdm;
    bool supportsBoost = g->supportsBoostCfg;
    GameBoostPreset boostPreset = supportsBoost ? g->boostPreset : GameBoostPreset::Off;
    bool gameBoost = (boostPreset != GameBoostPreset::Off);
    LiveConfig live = live_;
    if (runtime != GameRuntime::LeptonAndroid) {
        live.setExtra("affinity", cpuAffinity ? "1" : "0");
    }
    LaunchOptionsClient* lo = lo_;
    SteamVrBridge* vr = vr_;

    post([this, paths, appid, name, installDir, runtime, engProf, layerEnabled, cpuAffinity, fdm, supportsBoost, boostPreset, gameBoost, live, lo, vr] {
        std::string err, verified;
        bool updatedLo = false;
        writeLiveConfigs(paths, appid, live, nullptr);
        if (supportsBoost && !applyGameBoostPreset(installDir, boostPreset, &err)) {
            postResult([this, err] {
                launchBusy_ = false;
                setStatus(StatusLine::Error, "Pre-launch boost cfg failed: " + err);
            });
            return;
        }
        ProfilesDb db(paths.profilesJson());
        db.load();
        db.setCpuAffinity(appid, cpuAffinity);
        if (supportsBoost) db.setGameBoostPreset(appid, boostPreset);
        if (layerEnabled) {
            StageResult st = ensureLayersStaged(paths);
            if (!st.error.empty()) {
                postResult([this, st] {
                    launchBusy_ = false;
                    setStatus(StatusLine::Error, "Layer staging failed: " + st.error);
                });
                return;
            }
            if (lo) {
                std::string cur, loErr;
                std::string wantOpts = buildAppLaunchOpts(paths, appid, runtime, engProf, cpuAffinity, gameBoost, fdm, live);
                if (lo->get(appid, cur, loErr) && cur != wantOpts && lo->set(appid, wantOpts, verified, loErr)) {
                    db.recordEnabled(appid, cur, wantOpts);
                    updatedLo = true;
                }
            }
        } else if (lo) {
            std::string cur, loErr;
            if (lo->get(appid, cur, loErr) && launchOptionsEnabled(cur)) {
                std::string orig = db.origLaunchOptions(appid);
                if (lo->set(appid, orig, verified, loErr)) {
                    db.recordDisabled(appid);
                    updatedLo = true;
                }
            }
        }
        db.save(nullptr);

        bool launched = false;
        if (vr && vr->connected()) launched = vr->launchApp(appid, err);
        if (!launched && lo) launched = lo->launchGame(appid, err);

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
                setStatus(StatusLine::Error, "Launch failed: " + (err.empty() ? std::string("SteamVR/Steam unavailable") : err));
                return;
            }
            if (layerEnabled && runtime != GameRuntime::LeptonAndroid) {
                affinityTrackAppId_ = appid;
                affinityTrackStartMs_ = nowMs_;
                affinityTrackNextMs_ = nowMs_ + 1500.0;
            }
            if (vr_) vr_->hideDashboardOverlay();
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
        bool isEnabled = g ? g->enabled : launchOptionsEnabled(db_.lastKnownLaunchOptions(active));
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
        lc.getExtraInt("fxaa", 1) != 0, lc.hud != 0, lc.sharpness,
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
    bool isOpenXrEnabled = false;
    if (g) {
        isOpenXrEnabled = g->enabled && (g->runtime != GameRuntime::OpenVrLegacy);
    } else {
        // Support immediate 90-100 Hz gaze broker even before the user opens the dashboard for the first time!
        std::string lo = db_.lastKnownLaunchOptions(active);
        isOpenXrEnabled = (lo.find("SF_VR_ENABLE_OPENXR=1") != std::string::npos ||
                           lo.find("LEPTON_ENV_SF_VR_ENABLE_OPENXR=1") != std::string::npos);
    }
    if (!isOpenXrEnabled) {
        fastGazeNeeded_ = false;
        return;
    }
    const LiveConfig& lc = activeSceneLiveCached(active, nowMs);
    if (lc.getExtraInt("eyetrack", 0) != 1) {
        fastGazeNeeded_ = false;
        return;
    }

    fastGazeNeeded_ = true;
    if ((nowMs - lastGazeBrokerMs_) < 9.5) return;

    float lNdc[2] = {0.0f, 0.0f}, rNdc[2] = {0.0f, 0.0f};
    bool ok = vr_->sampleEyeGaze(lNdc, rNdc);
    lastGazeBrokerMs_ = nowMs;
    gazeBrokerSeq_ += 2u;
    writeGazeBrokerPacket(paths_, gazeBrokerSeq_, ok, lNdc, rNdc);
}

void HudApp::onSceneChanged(double nowMs) {
    nowMs_ = nowMs;
    if (!vr_ || !vr_->connected()) return;
    uint32_t active = vr_->activeSceneAppId();
    activeAppId_ = active;
    refreshCompositorLease(nowMs, true);
    if (!active) {
        affinityTrackAppId_ = 0;
        return;
    }
    const GameInfo* g = findGame(active);
    // CRITICAL ISOLATION: NEVER modify OS thread CPU affinity for disabled or unconfigured games!
    if (g && g->enabled && g->runtime != GameRuntime::LeptonAndroid) {
        affinityTrackAppId_ = active;
        affinityTrackStartMs_ = nowMs;
        affinityTrackNextMs_ = nowMs + 1000.0;
    } else {
        affinityTrackAppId_ = 0;
    }
}

void HudApp::pollBackgroundAffinity(double nowMs) {
    refreshCompositorLease(nowMs, false);
    refreshGazeBroker(nowMs);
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
    for (int i = 0; i < kPresetCount; ++i) {
        const Preset& p = kPresets[i];
        if (live_.mode == p.mode && live_.compare == p.compare && live_.roi == p.roi && live_.hud == p.hud &&
            live_.renderPx == p.renderPx && std::fabs(live_.sharpness - p.sharpness) < 0.005 &&
            (selected_ == 0 || (targetPx_ == p.targetPx && hz_ == p.hz)))
            return i;
    }
    return -1;
}

void HudApp::onShown(double nowMs) {
    nowMs_ = nowMs;
    if (!discoveredOnce_ && !discovering_) refreshGames();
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
    double age = nowMs - status_.atMs;
    if (age >= 6000.0 && age < 6000.0 + 600.0) dirty = true;  // toast fade-out frames
    return dirty;
}

// ---------------------------------------------------------------------------------------------
// Widgets

int HudApp::segmented(Ui& ui, const std::string& id, const Rect& r, const std::vector<std::string>& labels, int selected,
                      bool enabled, uint32_t disabledMask) {
    const Theme& t = ui.theme;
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
        ui.dl.rrect(s, rad - 3, enabled ? t.accentHi : t.strokeHi, enabled ? t.accent : t.stroke);
    }
    int clicked = -1;
    for (int i = 0; i < n; ++i) {
        bool itemEnabled = enabled && ((disabledMask & (1u << static_cast<uint32_t>(i))) == 0u);
        Rect c{r.x + pad + cw * static_cast<float>(i), r.y + pad, cw, r.h - 2 * pad};
        Ui::Hit h = ui.interact(id + "." + std::to_string(i), c, itemEnabled);
        float hv = ui.anim(id + "." + std::to_string(i) + "#hover", h.hovered && i != selected ? 1.0f : 0.0f);
        if (hv > 0.01f) ui.dl.rrect(c, rad - 3, rgb(0xFFFFFF, 0.07f * hv));
        if (i > 0 && i != selected && i - 1 != selected)
            ui.dl.rrect(Rect{c.x - 0.5f, c.y + 11, 1, c.h - 22}, 0.5f, withAlpha(t.stroke, 0.8f));
        Color tc = i == selected ? rgb(0xFFFFFF) : (itemEnabled ? t.text : t.faint);
        ui.dl.textIn(ui.font, c.inset(4), kBody, tc, labels[static_cast<size_t>(i)], Align::Center, i == selected ? 0.35f : 0.1f);
        if (h.clicked && i != selected) clicked = i;
    }
    return clicked;
}

bool HudApp::toggle(Ui& ui, const std::string& id, const Rect& r, bool on, bool enabled) {
    const Theme& t = ui.theme;
    Ui::Hit h = ui.interact(id, r, enabled);
    float k = ui.anim(id + "#on", on ? 1.0f : 0.0f, 18.0f);
    Color track = lerp(t.well, t.accent, k);
    if (!enabled) track = lerp(track, t.well, 0.6f);
    ui.dl.rrect(r, r.h * 0.5f, track);
    ui.dl.stroke(r, r.h * 0.5f, 1, lerp(t.strokeHi, t.accentHi, k));
    float kr = r.h * 0.5f - 4;
    float kx = r.x + 4 + kr + (r.w - 8 - 2 * kr) * k;
    ui.dl.shadow(Rect{kx - kr, r.cy() - kr + 1.5f, kr * 2, kr * 2}, kr, 3, rgb(0x000000, 0.45f));
    ui.dl.circle(kx, r.cy(), kr + (h.hovered ? 1.5f : 0.0f), enabled ? rgb(0xFFFFFF) : t.dim);
    return h.clicked;
}

bool HudApp::slider(Ui& ui, const std::string& id, const Rect& r, double& value, double lo, double hi, double step,
                    bool enabled, bool& released) {
    const Theme& t = ui.theme;
    released = false;
    Rect track{r.x + 14, r.cy() - 4, r.w - 28, 8};
    Ui::Hit h = ui.interact(id, r, enabled, /*captureDrag=*/true);
    bool changed = false;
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
    double f = (value - lo) / (hi - lo);
    float fx = track.x + static_cast<float>(f) * track.w;
    ui.dl.rrect(track, 4, t.well);
    ui.dl.stroke(track, 4, 1, t.stroke);
    ui.dl.rrect(Rect{track.x, track.y, fx - track.x, track.h}, 4, enabled ? t.accentHi : t.strokeHi, enabled ? t.accent : t.stroke);
    float grow = ui.anim(id + "#knob", (h.hovered || h.held) ? 1.0f : 0.0f);
    float kr = 13 + 3 * grow;
    if (h.held) ui.dl.circle(fx, r.cy(), kr + 10, withAlpha(t.accent, 0.18f));
    ui.dl.shadow(Rect{fx - kr, r.cy() - kr + 2, kr * 2, kr * 2}, kr, 4, rgb(0x000000, 0.5f));
    ui.dl.circle(fx, r.cy(), kr, enabled ? rgb(0xFFFFFF) : t.dim);
    ui.dl.circle(fx, r.cy(), kr - 5, enabled ? t.accent : t.strokeHi);
    return changed;
}

bool HudApp::button(Ui& ui, const std::string& id, const Rect& r, const std::string& label, bool primary, bool enabled) {
    const Theme& t = ui.theme;
    Ui::Hit h = ui.interact(id, r, enabled);
    float hv = ui.anim(id + "#hover", h.hovered ? 1.0f : 0.0f);
    Color top = primary ? t.accentHi : t.panelHi;
    Color bot = primary ? t.accent : t.panel;
    if (h.held) std::swap(top, bot);
    ui.dl.rrect(r, 12, lerp(top, rgb(0xFFFFFF), 0.08f * hv), lerp(bot, rgb(0xFFFFFF), 0.06f * hv));
    ui.dl.stroke(r, 12, 1, primary ? withAlpha(t.accentHi, 0.6f) : t.strokeHi);
    ui.dl.textIn(ui.font, r, kBody, enabled ? t.text : t.faint, label, Align::Center, 0.2f);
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

// ---------------------------------------------------------------------------------------------
// Layout

void HudApp::drawIcon(DrawList& dl, const FontAtlas& font, float size) const {
    const Theme t;
    float s = size / 256.0f;
    Rect bg{8 * s, 8 * s, 240 * s, 240 * s};
    dl.shadow(Rect{bg.x, bg.y + 4 * s, bg.w, bg.h}, 56 * s, 8 * s, rgb(0x000000, 0.5f));
    dl.rrect(bg, 56 * s, rgb(0x22344A), rgb(0x0C131B));
    dl.stroke(bg, 56 * s, 3 * s, withAlpha(t.accentHi, 0.55f));
    float th = 14 * s;
    float a = 62 * s, b = 194 * s, l = 34 * s;
    Color c = t.accentHi;
    dl.line(a, a, a + l, a, th, c);
    dl.line(a, a, a, a + l, th, c);
    dl.line(b, a, b - l, a, th, c);
    dl.line(b, a, b, a + l, th, c);
    dl.line(a, b, a + l, b, th, c);
    dl.line(a, b, a, b - l, th, c);
    dl.line(b, b, b - l, b, th, c);
    dl.line(b, b, b, b - l, th, c);
    dl.textIn(font, Rect{0, 92 * s, size, 72 * s}, 78 * s, rgb(0xFFFFFF), "SR", Align::Center, 1.4f * s);
    dl.rrect(Rect{100 * s, 176 * s, 56 * s, 8 * s}, 4 * s, t.accent);
}

void HudApp::drawBackground(Ui& ui) {
    const Theme& t = ui.theme;
    float W = ui.dl.width(), H = ui.dl.height();
    ui.dl.rrect(Rect{0, 0, W, H}, 0, t.bg1, t.bg0);
    ui.dl.shadow(Rect{-160, -220, 620, 420}, 210, 160, withAlpha(t.accent, 0.10f));
    ui.dl.shadow(Rect{W - 420, H - 160, 560, 360}, 180, 160, withAlpha(t.npu, 0.05f));
}

void HudApp::drawHeader(Ui& ui, const Rect& r) {
    const Theme& t = ui.theme;
    card(ui, r, "", "");
    Rect badge{r.x + 18, r.y + 14, 48, 48};
    ui.dl.shadow(Rect{badge.x, badge.y + 3, badge.w, badge.h}, 14, 6, withAlpha(t.accent, 0.35f));
    ui.dl.rrect(badge, 14, t.accentHi, t.accentDeep);
    ui.dl.textIn(ui.font, badge, 20, rgb(0xFFFFFF), "SR", Align::Center, 0.7f);
    ui.dl.textIn(ui.font, Rect{r.x + 80, r.y + 14, 360, 48}, kTitle, t.text, "Upscaler", Align::Left, 0.45f);

    // Status pills (right aligned): running game + display refresh
    std::string running = "No VR game running";
    if (activeAppId_) {
        const GameInfo* g = nullptr;
        for (const GameInfo& gi : games_)
            if (gi.appid == activeAppId_) g = &gi;
        running = g ? g->name : strfmt("steam.app.%u", activeAppId_);
    }
    std::string hzText = displayHz_ > 1.0f ? strfmt("%.0f Hz", static_cast<double>(displayHz_)) : std::string("\xE2\x80\x94 Hz");
    struct Pill {
        std::string text;
        Color dot;
        float maxW;
    };
    Pill pills[] = {{running, activeAppId_ ? t.good : t.faint, 380}, {hzText, t.good, 120}};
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
    std::string backend = backendLabel(layerTelem_);
    Color bc = backend == "Hexagon NPU" ? t.npu
             : backend == "Direct GLES 3.2" ? t.gles
             : backend == "Direct Vulkan" ? t.accentHi
             : backend == "Layer GPU" ? t.warn
                                      : t.faint;
    std::string eyes = layerTelem_.valid && layerTelem_.ageSec < 5.0 && layerTelem_.appW
                           ? strfmt("%u\xC2\xB2 \xE2\x86\x92 %u\xC2\xB2", layerTelem_.appW, layerTelem_.outW)
                           : std::string("layer inactive");
    double budgetMs = displayHz_ > 1.0f ? 1000.0 / displayHz_ : 1000.0 / 90.0;
    double hzRef = displayHz_ > 1.0f ? displayHz_ : 90.0;
    double appFps = rates_.valid ? rates_.appFps : (layerTelem_.valid && layerTelem_.ageSec < 5.0 ? layerTelem_.fps : NAN);
    double reproj = rates_.valid ? rates_.reprojFps : NAN;
    double dropped = rates_.valid ? rates_.droppedPerSec : NAN;
    double gpuMs = (vr_ && vr_->connected() && rates_.gpuMs > 0.0) ? rates_.gpuMs : NAN;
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
         std::isfinite(appFps) ? (appFps >= hzRef * 0.95 ? t.good : t.warn) : t.faint,
         "reproj " + fmtNum(reproj, "%.0f") + " \xC2\xB7 drop " + fmtNum(dropped, "%.0f") + "/s", 1.0f},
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
    card(ui, r, "VR LIBRARY", "");
    ui.dl.textIn(ui.font, Rect{r.x + 150, r.y + 14, r.w - 216, 22}, kCaps, t.faint,
                 discovering_ ? "scanning\xE2\x80\xA6" : strfmt("%zu titles", games_.size()), Align::Right);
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

    ui.pushClip(content);
    for (size_t i = 0; i < ids.size(); ++i) {
        uint32_t id = ids[i];
        Rect row{content.x, content.y + static_cast<float>(i) * (rowH + gap) - static_cast<float>(listScroll_), content.w, rowH};
        if (row.bottom() < content.y || row.y > content.bottom()) continue;
        Ui::Hit h = ui.interact(strfmt("game.%u", id), row);
        bool sel = id == selected_;
        float hv = ui.anim(strfmt("game.%u#hover", id), h.hovered ? 1.0f : 0.0f);
        if (sel) {
            ui.dl.rrect(row, 14, withAlpha(t.accent, 0.22f), withAlpha(t.accent, 0.10f));
            ui.dl.stroke(row, 14, 1, withAlpha(t.accentHi, 0.6f));
            ui.dl.rrect(Rect{row.x + 6, row.y + 16, 5, rowH - 32}, 2.5f, t.accentHi);
        } else if (hv > 0.01f) {
            ui.dl.rrect(row, 14, rgb(0xFFFFFF, 0.06f * hv));
        }
        const GameInfo* g = nullptr;
        for (const GameInfo& gi : games_)
            if (gi.appid == id) g = &gi;
        std::string name = g ? g->name : std::string("All games");
        std::string sub = g ? std::string(runtimeLabel(g->runtime)) : std::string("global default \xC2\xB7 live.ini");
        bool running = id && id == activeAppId_;
        float rightW = running ? 110.0f : 36.0f;
        ui.dl.textIn(ui.font, Rect{row.x + 22, row.y + 8, row.w - 30 - rightW, 30}, 21, g && !g->supported() ? t.dim : t.text,
                     name, Align::Left, sel ? 0.35f : 0.15f);
        ui.dl.textIn(ui.font, Rect{row.x + 22, row.y + 39, row.w - 30 - rightW, 20}, kSmall, t.dim, sub, Align::Left);
        if (running) {
            Rect pill{row.right() - 104, row.cy() - 14, 90, 28};
            ui.dl.rrect(pill, 14, withAlpha(t.good, 0.18f));
            ui.dl.stroke(pill, 14, 1, withAlpha(t.good, 0.6f));
            ui.dl.textIn(ui.font, pill, 13, t.good, "RUNNING", Align::Center, 0.4f);
        } else if (g) {
            Color dot = !g->supported() ? t.faint : g->enabled ? t.good : t.strokeHi;
            ui.dl.circle(row.right() - 22, row.cy(), 6.5f, dot);
            if (g->enabled) ui.dl.circle(row.right() - 22, row.cy(), 11, withAlpha(t.good, 0.18f));
        }
        if (h.clicked && id != selected_) selectApp(id);
    }
    if (games_.empty()) {
        Rect msg{content.x, content.y + rowH + gap + 24, content.w, 28};
        ui.dl.textIn(ui.font, msg, 18, t.faint, discovering_ ? "Scanning Steam library\xE2\x80\xA6" : "No installed VR titles found",
                     Align::Center);
    }
    ui.popClip();
    if (maxScroll > 0) {
        float barH = std::max(40.0f, content.h * content.h / contentH);
        float by = content.y + (content.h - barH) * static_cast<float>(listScroll_ / maxScroll);
        ui.dl.rrect(Rect{r.right() - 7, by, 4, barH}, 2, withAlpha(t.strokeHi, 0.9f));
    }
}

void HudApp::drawGameHeader(Ui& ui, const Rect& r) {
    const Theme& t = ui.theme;
    card(ui, r, "", "");
    const GameInfo* g = selectedGame();
    std::string name = g ? g->name : std::string("All games");
    std::string sub = g ? strfmt("%s \xC2\xB7 AppID %u", runtimeLabel(g->runtime), g->appid)
                        : std::string("Default for games without their own profile");
    float rightW = g ? 404.0f : 270.0f;
    ui.dl.textIn(ui.font, Rect{r.x + 24, r.y + 8, r.w - rightW - 30, 34}, kName, t.text, name, Align::Left, 0.45f);
    ui.dl.textIn(ui.font, Rect{r.x + 24, r.y + 44, r.w - rightW - 30, 22}, kSmall, t.dim, sub, Align::Left);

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
    std::string state = enableBusy_ ? "Applying\xE2\x80\xA6" : g->enabled ? "Upscaler ON" : "Upscaler OFF";
    ui.dl.textIn(ui.font, Rect{sw.x - 178, r.y + 10, 166, 28}, kBody, g->enabled ? t.text : t.dim, state, Align::Right, 0.4f);
    ui.dl.textIn(ui.font, Rect{sw.x - 178, r.y + 40, 166, 20}, kCaps, t.faint,
                 g->launchOptionsKnown ? "via Launch Options" : "Launch Options (cached)", Align::Right);

    bool isRunning = (g->appid == activeAppId_);
    std::string launchLbl = launchBusy_ ? "Starting\xE2\x80\xA6" : (isRunning ? "Running" : "Launch");
    Rect launchBtn{sw.x - 190 - 122, r.cy() - 21, 122, 42};
    if (button(ui, "game.launch", launchBtn, launchLbl, /*primary=*/!isRunning, !enableBusy_ && !launchBusy_ && !isRunning)) {
        launchSelected();
    }
}

void HudApp::drawPresets(Ui& ui, const Rect& r) {
    const Theme& t = ui.theme;
    card(ui, r, "1-CLICK PRESETS", "");
    int active = matchingPreset();
    const float gap = 12;
    float w = (r.w - 36 - gap * (kPresetCount - 1)) / kPresetCount;
    for (int i = 0; i < kPresetCount; ++i) {
        const Preset& p = kPresets[i];
        Rect c{r.x + 18 + (w + gap) * static_cast<float>(i), r.y + 40, w, r.h - 52};
        std::string id = strfmt("preset.%d", i);
        Ui::Hit h = ui.interact(id, c);
        float hv = ui.anim(id + "#hover", h.hovered ? 1.0f : 0.0f);
        bool on = i == active;
        float k = ui.anim(id + "#on", on ? 1.0f : 0.0f, 14.0f);
        ui.dl.shadow(Rect{c.x, c.y + 3 + 2 * hv, c.w, c.h}, 14, 6 + 6 * hv, rgb(0x000000, 0.30f + 0.15f * hv));
        ui.dl.rrect(c, 14, lerp(lerp(t.panelHi, rgb(0x26323F), hv), t.accentDeep, 0.55f * k),
                    lerp(lerp(t.well, t.panel, hv), rgb(0x0E2236), 0.6f * k));
        ui.dl.stroke(c, 14, on ? 2.0f : 1.0f, on ? t.accentHi : lerp(t.stroke, t.strokeHi, hv));
        Color accent = i == 0 ? t.good : t.accentHi;
        if (on) {
            float ccx = c.right() - 20, ccy = c.y + 18;
            ui.dl.circle(ccx, ccy, 10, t.accent);
            ui.dl.line(ccx - 4.5f, ccy, ccx - 1, ccy + 3.5f, 2.4f, rgb(0xFFFFFF));
            ui.dl.line(ccx - 1, ccy + 3.5f, ccx + 5, ccy - 3.5f, 2.4f, rgb(0xFFFFFF));
        }
        ui.dl.textIn(ui.font, Rect{c.x + 14, c.y + 6, c.w - 46, 20}, kSmall, accent, p.caption, Align::Left, 0.45f);
        ui.dl.textIn(ui.font, Rect{c.x + 14, c.y + 26, c.w - 22, 24}, kBody, t.text, p.name, Align::Left, 0.4f);
        ui.dl.textIn(ui.font, Rect{c.x + 14, c.y + 50, c.w - 22, 18}, 15, t.dim, p.detail, Align::Left);
        if (h.clicked) applyPreset(i);
    }
}

float HudApp::liveCardHeight() const { return advanced_ ? 424.0f : 156.0f; }

void HudApp::drawLive(Ui& ui, const Rect& r) {
    const Theme& t = ui.theme;
    card(ui, r, "LIVE \xC2\xB7 APPLIES INSTANTLY", "");
    const GameInfo* g = selectedGame();
    bool enabled = !g || g->supported();
    const float lw = 170, x0 = 22, rowH = 48;
    float cw = r.w - x0 - lw - 22;

    // Advanced settings toggler (card header, right)
    Rect advSw{r.right() - 22 - 60, r.y + 9, 60, 32};
    ui.dl.textIn(ui.font, Rect{advSw.x - 170, advSw.y, 158, advSw.h}, kSmall, advanced_ ? t.text : t.dim, "Advanced settings",
                 Align::Right, 0.2f);
    if (toggle(ui, "live.advanced", advSw, advanced_)) {
        advanced_ = !advanced_;
        revealAdvanced_ = advanced_;
    }

    // Foveal ROI (+ hover description)
    float y = r.y + 42;
    std::string roiLabel = "Foveal ROI";
    float lwText = ui.font.measure(roiLabel, kBody);
    Rect info{r.x + x0 + lwText + 10, y + rowH * 0.5f - 12, 24, 24};
    Ui::Hit ih = ui.interact("live.roi.info", Rect{r.x + x0, y + 4, lwText + 44, rowH - 8});
    rowLabel(ui, Rect{r.x + x0, y, lw, rowH}, roiLabel);
    ui.dl.circle(info.cx(), info.cy(), 11, ih.hovered ? t.accent : t.well);
    ui.dl.stroke(info, 12, 1.5f, ih.hovered ? t.accentHi : t.strokeHi);
    ui.dl.textIn(ui.font, info, 15, ih.hovered ? rgb(0xFFFFFF) : t.dim, "i", Align::Center, 0.5f);
    if (ih.hovered) {
        tooltip_.show = true;
        tooltip_.anchor = Rect{r.x + x0, y, lw, rowH};
        tooltip_.title = "Foveal ROI";
        tooltip_.text =
            "Diameter (in game render pixels) of the central region that gets the high-quality upscaler. "
            "The periphery outside it uses a cheap bilinear pass. Bigger looks sharper further from the "
            "lens center but costs more GPU time. 616\xE2\x80\x93" "768 px suits most games.";
    }
    double roi = live_.roi;
    bool rel = false;
    float sw = cw - 110;
    if (slider(ui, "live.roi", Rect{r.x + x0 + lw, y, sw, rowH}, roi, 128, 1536, 4, enabled, rel) || rel) {
        LiveConfig c = live_;
        c.roi = static_cast<int>(roi);
        setLive(c, rel);
    }
    ui.dl.textIn(ui.font, Rect{r.x + x0 + lw + sw, y, 110, rowH}, 22, t.text, strfmt("%d px", live_.roi), Align::Right, 0.4f);

    // Sharpness
    y += rowH + 8;
    rowLabel(ui, Rect{r.x + x0, y, lw, rowH}, "Sharpness");
    double sh = live_.sharpness;
    if (slider(ui, "live.sharpness", Rect{r.x + x0 + lw, y, sw, rowH}, sh, 0.0, 1.5, 0.05, enabled, rel) || rel) {
        LiveConfig c = live_;
        c.sharpness = sh;
        setLive(c, rel);
    }
    ui.dl.textIn(ui.font, Rect{r.x + x0 + lw + sw, y, 110, rowH}, 22, t.text, strfmt("%.2f", live_.sharpness), Align::Right, 0.4f);

    if (!advanced_) return;

    // Advanced: mode (SGSR 1 | Catmull | SGSR 2 | Pass), A/B compare (Off | Split) and per-runtime capability gating
    y += rowH + 10;
    ui.dl.rrect(Rect{r.x + x0, y, r.w - 2 * x0, 1}, 0.5f, withAlpha(t.strokeHi, 0.8f));
    y += 10;
    bool isOpenVr = !g || (g->runtime == GameRuntime::OpenVrLegacy);
    bool isSourceEngine = !g || g->supportsBoostCfg || (g->engineProfile == SF_ENGINE_SOURCE_DXVK9);
    std::string base = baseMode(live_.mode);
    bool split = modeIsSplit(live_.mode);
    rowLabel(ui, Rect{r.x + x0, y, lw, rowH}, "Mode");
    int modeIdx = base == "sgsr1"    ? 0
                : base == "crisp"    ? 1
                : base == "fgpu"     ? 2
                : base == "sgsr2"    ? (isOpenVr ? 3 : 0) // OpenXR lacks depth submission -> runs SGSR 1
                : base == "passthru" ? 4 : -1;
    uint32_t modeDisabledMask = isOpenVr ? 0u : (1u << 3u); // SGSR 2 requires OpenVR depth + projection
    float modeBarW = std::min(580.0f, cw);
    int nm = segmented(ui, "live.mode", Rect{r.x + x0 + lw, y + 2, modeBarW, rowH - 4}, kModeOpts, modeIdx, enabled, modeDisabledMask);
    if (modeIdx < 0 && cw > modeBarW + 12.0f)
        ui.dl.textIn(ui.font, Rect{r.x + x0 + lw + modeBarW + 8.0f, y, cw - modeBarW - 8.0f, rowH}, kSmall, t.faint, "current: " + live_.mode, Align::Left);
    if (nm >= 0) {
        LiveConfig c = live_;
        if (nm == 4) {
            c.mode = "passthru";
        } else {
            std::string nb = nm == 0 ? "sgsr1" : nm == 1 ? "crisp" : nm == 2 ? "fgpu" : "sgsr2";
            c.mode = split ? nb + "_split" : nb;
            if (nm == 1) {
                c.setExtra("compalgo", "crisp");
            } else if (!c.getExtraStr("compalgo").empty()) {
                c.setExtra("compalgo", "calm");
            }
        }
        setLive(c, true);
    }

    y += rowH + 10;
    rowLabel(ui, Rect{r.x + x0, y, lw, rowH}, "A/B compare");
    int abIdx = !split ? 0 : 1;
    int na = segmented(ui, "live.ab", Rect{r.x + x0 + lw, y + 2, 260, rowH - 4}, kAbOpts, abIdx, enabled && base != "passthru");
    if (na >= 0) {
        LiveConfig c = live_;
        std::string b = (base == "sgsr1" || base == "crisp" || base == "fgpu" || (base == "sgsr2" && isOpenVr))
                            ? base : std::string("sgsr1");
        if (na == 0) {
            c.mode = b;
        } else {
            c.mode = b + "_split";
            c.compare = "catmull";
        }
        setLive(c, true);
    }
    Rect hudSw{r.right() - 22 - 60, y + (rowH - 32) * 0.5f, 60, 32};
    ui.dl.textIn(ui.font, Rect{hudSw.x - 150, y, 138, rowH}, kBody, t.dim, "Split HUD", Align::Right, 0.15f);
    if (toggle(ui, "live.hud", hudSw, live_.hud != 0, enabled)) {
        LiveConfig c = live_;
        c.hud = c.hud ? 0 : 1;
        setLive(c, true);
    }

    y += rowH + 8;
    rowLabel(ui, Rect{r.x + x0, y, lw, rowH}, "Eye Track");
    bool eyeTrackOn = live_.getExtraInt("eyetrack", 0) != 0;
    Rect etSw{r.x + x0 + lw, y + (rowH - 32) * 0.5f, 60, 32};
    if (toggle(ui, "live.eyetrack", etSw, eyeTrackOn, enabled)) {
        LiveConfig c = live_;
        c.setExtra("eyetrack", eyeTrackOn ? "0" : "1");
        setLive(c, true);
    }
    ui.dl.textIn(ui.font, Rect{etSw.right() + 12, y, 180, rowH}, kSmall, eyeTrackOn ? t.good : t.dim,
                 eyeTrackOn ? "Dynamic Gaze ROI" : "Fixed Lens Center", Align::Left, 0.2f);

    bool alphaCapable = enabled && isSourceEngine;
    bool alphaGazeOn = alphaCapable && (live_.getExtraInt("alphagaze", 0) != 0);
    Rect agSw{r.right() - 22 - 60, y + (rowH - 32) * 0.5f, 60, 32};
    ui.dl.textIn(ui.font, Rect{agSw.x - 186, y, 174, rowH}, kBody, alphaCapable ? (alphaGazeOn ? t.good : t.dim) : t.faint,
                 isSourceEngine ? "Gaze AlphaSS" : "AlphaSS (Source)", Align::Right, 0.15f);
    if (toggle(ui, "live.alphagaze", agSw, alphaGazeOn, alphaCapable)) {
        LiveConfig c = live_;
        c.setExtra("alphagaze", alphaGazeOn ? "0" : "1");
        setLive(c, true);
    }

    y += rowH + 8;
    rowLabel(ui, Rect{r.x + x0, y, lw, rowH}, "Zero-Copy");
    bool zcToggleable = enabled && isOpenVr;
    bool zeroCopyOn = isOpenVr ? (live_.getExtraInt("zerocopy", 0) != 0) : true; // OpenXR swapchain virtualization is always 0-copy
    Rect zcSw{r.x + x0 + lw, y + (rowH - 32) * 0.5f, 60, 32};
    if (toggle(ui, "live.zerocopy", zcSw, zeroCopyOn, zcToggleable)) {
        LiveConfig c = live_;
        c.setExtra("zerocopy", zeroCopyOn ? "0" : "1");
        setLive(c, true);
    }
    const char* zcDesc = !isOpenVr ? "Always Direct (OpenXR)"
                       : zeroCopyOn ? "Direct Submit (0 copy)" : "Internal Ring + Copy";
    ui.dl.textIn(ui.font, Rect{zcSw.right() + 12, y, 195, rowH}, kSmall, zeroCopyOn ? t.good : t.dim,
                 zcDesc, Align::Left, 0.2f);

    bool compFuseOn = live_.getExtraInt("compfuse", 0) != 0;
    Rect cfSw{r.right() - 22 - 60, y + (rowH - 32) * 0.5f, 60, 32};
    ui.dl.textIn(ui.font, Rect{cfSw.x - 178, y, 166, rowH}, kBody, compFuseOn ? t.good : t.dim, "Comp Fuse", Align::Right, 0.15f);
    if (toggle(ui, "live.compfuse", cfSw, compFuseOn, enabled)) {
        LiveConfig c = live_;
        c.setExtra("compfuse", compFuseOn ? "0" : "1");
        setLive(c, true);
    }

    y += rowH + 8;
    std::string splitDesc = base == "sgsr2" ? "A/B: left half SGSR 1, right half SGSR 2 (temporal)"
                          : base == "crisp" ? "A/B: left half Catmull, right half Crisp (vector)"
                          : base == "fgpu"  ? "A/B: left half Catmull, right half Catmull + RCAS"
                                            : "A/B: left half Catmull, right half SGSR 1";
    std::string singleDesc = base == "passthru" ? "Low-res passthrough (0 app upscale \xC2\xB7 SteamVR foveated sharpen)"
                           : base == "crisp"    ? "Crisp RGB vector reconstruction (geometric VR & fonts \xC2\xB7 FXAA bypassed)"
                                                : "Single upscaler across the view";
    ui.dl.textIn(ui.font, Rect{r.x + x0, y, r.w - 2 * x0, 18}, kCaps, t.faint,
                 (split ? splitDesc : singleDesc) +
                     (footerInfo.empty() ? std::string() : "  \xC2\xB7  " + footerInfo),
                 Align::Left);
}

void HudApp::drawNextLaunch(Ui& ui, const Rect& r) {
    const Theme& t = ui.theme;
    card(ui, r, "NEXT LAUNCH & OPTIMIZATIONS",
         selected_ ? "applied on Launch or next start" : "pick a game for per-title options");
    const GameInfo* g = selectedGame();
    bool enabled = !g || g->supported();
    bool vrOk = selected_ != 0 && enabled;
    const float lw = 170, x0 = 22, rowH = 46;
    float cw = r.w - x0 - lw - 22;

    float y = r.y + 42;
    rowLabel(ui, Rect{r.x + x0, y, lw, rowH}, "Render size");
    std::vector<std::string> rp;
    for (int px : kRenderPxOptions) rp.push_back(std::to_string(px));
    float segW = cw - 150;
    int ri = segmented(ui, "next.render", Rect{r.x + x0 + lw, y + 2, segW, rowH - 4}, rp, indexOf(kRenderPxOptions, live_.renderPx),
                       enabled);
    if (ri >= 0) {
        LiveConfig c = live_;
        c.renderPx = kRenderPxOptions[ri];
        setLive(c, true);
    }
    std::string scaleText = live_.renderPx > 0 && targetPx_ > 0
                                ? strfmt("\xC3\x97%.2f", static_cast<double>(live_.renderPx) / targetPx_)
                                : strfmt("\xC3\x97%.2f", live_.scale);
    ui.dl.textIn(ui.font, Rect{r.x + x0 + lw + segW, y, 150, rowH}, 22, t.text, scaleText, Align::Right, 0.35f);

    y += rowH + 8;
    rowLabel(ui, Rect{r.x + x0, y, lw, rowH}, "Display res");
    std::vector<std::string> tp;
    for (int px : kTargetPxOptions) tp.push_back(std::to_string(px));
    float tW = 368;
    int ti = segmented(ui, "next.target", Rect{r.x + x0 + lw, y + 2, tW, rowH - 4}, tp,
                       vrOk ? indexOf(kTargetPxOptions, targetPx_) : -1, vrOk);
    if (ti >= 0) setTargetPx(kTargetPxOptions[ti]);
    float hx = r.x + x0 + lw + tW + 14;
    float hW = r.right() - 22 - hx;
    int hi = segmented(ui, "next.hz", Rect{hx, y + 2, hW, rowH - 4}, kHzOpts, vrOk ? indexOf(kHzOptions, hz_) : -1, vrOk);
    if (hi >= 0) setHz(kHzOptions[hi]);

    // Per-game CPU Affinity toggle + 4-way Engine Boost Preset picker (Off / Perf / Bal / Qual)
    y += rowH + 8;
    ui.dl.rrect(Rect{r.x + x0, y, r.w - 2 * x0, 1}, 0.5f, withAlpha(t.strokeHi, 0.7f));
    y += 8;
    const float optH = 44;
    float innerW = r.w - 2 * x0;
    float leftW = 282.0f;

    // Left column: CPU Affinity
    float ax = r.x + x0;
    std::string affLbl = "CPU Affinity";
    float affTw = ui.font.measure(affLbl, kBody);
    Rect affInfo{ax + affTw + 8, y + optH * 0.5f - 12, 24, 24};
    Ui::Hit aih = ui.interact("game.affinity.info", Rect{ax, y + 4, affTw + 38, optH - 8});
    rowLabel(ui, Rect{ax, y, affTw + 4, optH}, affLbl);
    ui.dl.circle(affInfo.cx(), affInfo.cy(), 11, aih.hovered ? t.accent : t.well);
    ui.dl.stroke(affInfo, 12, 1.5f, aih.hovered ? t.accentHi : t.strokeHi);
    ui.dl.textIn(ui.font, affInfo, 15, aih.hovered ? rgb(0xFFFFFF) : t.dim, "i", Align::Center, 0.5f);
    if (aih.hovered) {
        tooltip_.show = true;
        tooltip_.anchor = Rect{ax, y, leftW, optH};
        tooltip_.title = "CPU Affinity Fix";
        tooltip_.text =
            "Pins the game main thread to Cortex-X4 Prime (CPU 7) and balances critical render & DXVK "
            "threads across Cortex-A720 cores (CPU 2-6) while steering around softapmanager.";
    }
    bool affCapable = g && g->runtime != GameRuntime::LeptonAndroid;
    bool affOn = affCapable && g->cpuAffinity;
    std::string affSub = !g ? "pick" : (!affCapable ? "N/A" : (affOn ? "A720" : "Off"));
    Rect affSw{ax + leftW - 62, y + (optH - 34) * 0.5f, 62, 34};
    ui.dl.textIn(ui.font, Rect{affInfo.right() + 4, y, affSw.x - affInfo.right() - 10, optH}, kSmall,
                 affOn ? t.good : t.faint, affSub, Align::Right, 0.2f);
    if (toggle(ui, "game.affinity", affSw, affOn, affCapable && !enableBusy_ && !launchBusy_)) {
        setCpuAffinity(!affOn);
    }

    // Center divider
    float divX = ax + leftW + 12;
    ui.dl.rrect(Rect{divX - 0.5f, y + 8, 1, optH - 16}, 0.5f, withAlpha(t.stroke, 0.8f));

    // Right column: Engine Boost Preset picker (Off / Perf / Bal / Qual)
    float bx = divX + 12;
    float rightW = (r.x + x0 + innerW) - bx;
    std::string bstLbl = "Boost";
    float bstTw = ui.font.measure(bstLbl, kBody);
    Rect bstInfo{bx + bstTw + 8, y + optH * 0.5f - 12, 24, 24};
    Ui::Hit bih = ui.interact("game.boost.info", Rect{bx, y + 4, bstTw + 38, optH - 8});
    rowLabel(ui, Rect{bx, y, bstTw + 4, optH}, bstLbl);
    ui.dl.circle(bstInfo.cx(), bstInfo.cy(), 11, bih.hovered ? t.accent : t.well);
    ui.dl.stroke(bstInfo, 12, 1.5f, bih.hovered ? t.accentHi : t.strokeHi);
    ui.dl.textIn(ui.font, bstInfo, 15, bih.hovered ? rgb(0xFFFFFF) : t.dim, "i", Align::Center, 0.5f);
    if (bih.hovered) {
        tooltip_.show = true;
        tooltip_.anchor = Rect{bx, y, rightW, optH};
        tooltip_.title = "Engine Boost Preset (sf_vr_boost.cfg)";
        tooltip_.text =
            "Off: untouched stock cfgs.  Perf: fast opaque cubemap water + grass off + 1.5x crisp skybox (max FPS).  "
            "Bal: refractive shoreline + 3D world-cubemap water + CPU-safe 800u grass (80/90 Hz) + 6x aniso + 1.5x skybox.  "
            "Qual: full stereo planar water + full 1200u grass + 8x aniso + LUT (restart game when switching Bal <-> Qual).";
    }
    bool bstCapable = g && g->supportsBoostCfg;
    int bstSel = bstCapable ? static_cast<int>(g->boostPreset) : -1;
    float segX = bstInfo.right() + 12;
    Rect bstSeg{segX, y + 3, (bx + rightW) - segX, optH - 6};
    int bi = segmented(ui, "game.boost", bstSeg, {"Off", "Perf", "Bal", "Qual"}, bstSel,
                       bstCapable && !enableBusy_ && !launchBusy_);
    if (bi >= 0) {
        setGameBoostPreset(static_cast<GameBoostPreset>(bi));
    }
}

void HudApp::drawToast(Ui& ui) {
    const Theme& t = ui.theme;
    double age = nowMs_ - status_.atMs;
    if (status_.text.empty() || age >= 6500.0) return;
    float alpha = age < 6000.0 ? 1.0f : 1.0f - static_cast<float>((age - 6000.0) / 500.0);
    float W = ui.dl.width(), H = ui.dl.height();
    float tw = std::min(W - 200, ui.font.measure(status_.text, 18));
    Rect box{(W - tw - 64) * 0.5f, H - 22 - 52, tw + 64, 52};
    Color c = status_.kind == StatusLine::Error ? t.bad : status_.kind == StatusLine::Ok ? t.good : t.accentHi;
    ui.dl.shadow(Rect{box.x, box.y + 6, box.w, box.h}, 26, 16, rgb(0x000000, 0.55f * alpha));
    ui.dl.rrect(box, 26, rgb(0x1C2733, 0.97f * alpha), rgb(0x141C25, 0.97f * alpha));
    ui.dl.stroke(box, 26, 1.5f, withAlpha(c, 0.7f * alpha));
    ui.dl.circle(box.x + 28, box.cy(), 6, withAlpha(c, alpha));
    ui.dl.textIn(ui.font, Rect{box.x + 44, box.y, tw + 4, box.h}, 18, withAlpha(t.text, alpha), status_.text, Align::Left, 0.1f);
}

void HudApp::drawTooltip(Ui& ui) {
    if (!tooltip_.show) return;
    const Theme& t = ui.theme;
    float W = ui.dl.width();
    const float w = 500, pad = 20, lineH = 24;
    float textH = ui.dl.textWrapped(ui.font, Rect{0, 0, w - 2 * pad, 0}, 17, t.text, tooltip_.text, lineH, false);
    float h = pad + 26 + 8 + textH + pad;
    float x = std::max(16.0f, std::min(W - w - 16, tooltip_.anchor.x));
    float y = tooltip_.anchor.y - h - 10;
    if (y < 16) y = tooltip_.anchor.bottom() + 10;
    Rect box{x, y, w, h};
    ui.dl.shadow(Rect{box.x, box.y + 8, box.w, box.h}, 16, 22, rgb(0x000000, 0.6f));
    ui.dl.rrect(box, 16, rgb(0x223142), rgb(0x18232F));
    ui.dl.stroke(box, 16, 1.5f, withAlpha(t.accentHi, 0.7f));
    ui.dl.textIn(ui.font, Rect{box.x + pad, box.y + pad - 2, w - 2 * pad, 26}, kBody, t.text, tooltip_.title, Align::Left, 0.4f);
    ui.dl.textWrapped(ui.font, Rect{box.x + pad, box.y + pad + 34, w - 2 * pad, textH}, 17, withAlpha(t.text, 0.88f),
                      tooltip_.text, lineH);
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
    Rect gh{rx, bodyY, rw, 78};
    drawGameHeader(ui, gh);

    // Right column scrolls when Advanced settings are expanded.
    Rect col{rx, gh.bottom() + gap, rw, bodyBottom - (gh.bottom() + gap)};
    const float presetsH = 122, nextH = 214;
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

}  // namespace sfhud
