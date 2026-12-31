// The Steam Frame upscaler flyout: state, actions (live ini, SteamVR settings, Launch Options) and the
// SteamOS-dark-themed panel layout built every frame with the immediate-mode UI.
#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "bugreport.h"
#include "model.h"
#include "steam_cdp.h"
#include "theater_session.h"
#include "ui.h"
#include "updater.h"

namespace sfhud {

// Implemented by the OpenVR runtime glue (and by fakes in tests / headless mode).
class SteamVrBridge {
public:
    virtual ~SteamVrBridge() = default;
    virtual bool connected() const = 0;
    virtual bool setAppInt(uint32_t appid, const char* key, int value, std::string& err) = 0;
    virtual bool getAppInt(uint32_t appid, const char* key, int& value) = 0;
    virtual bool removeAppKey(uint32_t appid, const char* key, std::string& err) {
        (void)appid;
        (void)key;
        err.clear();
        return true;
    }
    virtual bool sampleEyeGaze(float outLeftNdc[2], float outRightNdc[2]) {
        (void)outLeftNdc;
        (void)outRightNdc;
        return false;
    }
    virtual bool sampleTrustedEyeGaze(TrustedGazeObservation& out) {
        out = TrustedGazeObservation{};
        if (!sampleEyeGaze(out.leftNdc, out.rightNdc)) {
            out.forceNeutral = true;
            return false;
        }
        out.valid = true;
        out.eyeValid[0] = true;
        out.eyeValid[1] = true;
        out.confidencePct = 90u;
        out.protectionMarginDeg = 1.0f;
        return true;
    }
    virtual bool sampleTheaterOverlay(uint32_t appid, TheaterOverlaySample& out) {
        (void)appid;
        out = TheaterOverlaySample{};
        return false;
    }
    virtual void invalidateTheaterCalibration() {}
    virtual void onTrackingUniverseReset() { invalidateTheaterCalibration(); }
    virtual void onIpdChanged() { invalidateTheaterCalibration(); }
    virtual uint32_t activeSceneAppId() = 0;
    virtual uint32_t activeScenePid() { return 0; }
    virtual bool launchApp(uint32_t appid, std::string& err) {
        (void)appid;
        err = "SteamVR not connected";
        return false;
    }
    virtual bool setAutoLaunch(bool enable, std::string& err) {
        (void)enable;
        err.clear();
        return true;
    }
    virtual void hideDashboardOverlay() {}
    virtual bool sampleCompositor(CompositorSample& out) = 0;
    virtual float displayHz() = 0;
};

class JobRunner {
public:
    explicit JobRunner(bool async) : async_(async) {}
    ~JobRunner();
    void post(std::function<void()> job);
    void waitIdle();

private:
    void loop();
    bool async_;
    std::thread thread_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> queue_;
    bool busy_ = false;
    bool stop_ = false;
};

struct StatusLine {
    enum Kind { Info, Ok, Error } kind = Info;
    std::string text;
    double atMs = -1e9;
};

enum class UpdateState { Idle, Checking, UpToDate, Available, Installing, InstalledRestarting, Error };

class HudApp {
public:
    HudApp(HudPaths paths, SteamVrBridge* vr, LaunchOptionsClient* launchOptions, bool asyncJobs = true,
           ServiceControlClient* svc = nullptr, ReleaseUpdateClient* updater = nullptr,
           std::string versionOverride = "");
    ~HudApp();

    void refreshGames();
    void onShown(double nowMs);
    // Applies finished background jobs, flushes throttled writes and refreshes telemetry (2 Hz).
    // Returns true when the panel must be redrawn.
    bool tick(double nowMs, bool visible);
    void build(Ui& ui);
    void drawIcon(DrawList& dl, const FontAtlas& font, float size) const;
    void drawPerfOverlay(DrawList& dl, const FontAtlas& font, float width, float height) const;

    // Actions (also used by tests / CLI)
    void selectApp(uint32_t appid);
    void setLive(const LiveConfig& c, bool final);
    void applyPreset(int index);
    void setTargetPx(int px);
    void setHz(int hz);
    void setEnabled(bool enable);
    void setCpuAffinity(bool enable);
    void setFdm(bool enable);
    void setSceneVrs(int mode);
    void setPerfOverlay(bool enable);
    bool perfOverlayEnabled() const { return perfOverlay_; }
    // Samples telemetry at 4 Hz (250 ms) for the in-game bottom-center perf bar; returns true when redrawn needed.
    bool tickPerfOverlay(double nowMs, bool force = false);
    void setGameBoost(bool enable);
    void setGameBoostPreset(GameBoostPreset preset);
    void setFlatConfig(const SfFlatConfig& c);
    void setFlatResolution(const std::string& res);
    void applyFlatPreset(int index);
    void setHybridFlatMode(bool wantFlat);
    void setFavorite(uint32_t appid, bool fav);
    void toggleFavorite(uint32_t appid);
    void setSettingsOpen(bool open);
    bool settingsOpen() const { return settingsOpen_; }
    void setAutoStart(bool enable);
    bool autoStartEnabled() const { return autoStart_; }
    void setAutoUpdate(bool enable);
    bool autoUpdateEnabled() const { return autoUpdate_; }
    void unloadApp();
    bool shouldUnload() const { return unloadRequested_; }
    void startBugReport();
    void stopBugReport(const std::string& reason = "manual_stop");
    bool bugReportActive() const { return bugReportActive_; }
    bool bugReportBusy() const { return bugReportBusy_; }
    bool startupBugReportVerifiedOff() const { return startupBugReportVerifiedOff_; }
    double bugReportRemainingSec(double nowMs) const;
    const std::string& lastBugReportZip() const { return lastBugReportZip_; }
    size_t lastBugReportBytes() const { return lastBugReportBytes_; }
    bool lastBugReportRecovered() const { return lastBugReportRecovered_; }
    const std::string& bugReportError() const { return bugReportError_; }
    void setBugReportSkipSystemCommandsForTest(bool skip) { bugReportSkipSysCmds_ = skip; }
    void checkForUpdates(bool startupAuto = false);
    void installAvailableUpdate();
    UpdateState updateState() const { return updateState_; }
    const GithubReleaseInfo& latestRelease() const { return latestRelease_; }
    bool shouldRestartIntoUpdate() const { return restartIntoUpdate_; }
    const std::string& updatedBinaryPath() const { return updatedBinaryPath_; }
    bool isGithubReleaseInstall() const;
    std::string effectiveInstalledTag() const;
    void launchSelected();
    void onSceneChanged(double nowMs);
    void onTheaterReset();
    void pollBackgroundAffinity(double nowMs);
    bool needsFastBackgroundPoll() const { return fastGazeNeeded_ || flatSessions_.needsFastPoll(); }
    bool hasActiveFlatVrs() const { return flatSessions_.needsFastPoll(); }
    void waitJobs() { jobs_.waitIdle(); drainResults(); }
    // Writes any throttled live change immediately (hide / quit / shutdown).
    void flushLive() {
        if (liveDirty_) writeLiveNow();
    }

    const std::vector<GameInfo>& games() const { return games_; }
    uint32_t selectedAppId() const { return selected_; }
    uint32_t activeAppId() const { return activeAppId_; }
    const LiveConfig& live() const { return live_; }
    int targetPx() const { return targetPx_; }
    int hz() const { return hz_; }
    const StatusLine& status() const { return status_; }
    int matchingPreset() const;
    int matchingFlatPreset() const;
    bool advancedOpen() const { return advanced_; }
    bool isSelectedUpscalerOff() const;
    std::string appVersion = buildVersion();  // e.g. "v0.1.0" (GH release tag) or "local · Dec 25, 2026 02:05"
    std::string footerInfo;  // e.g. "Vulkan · Turnip Adreno 750 · Noto Sans" (shown under Advanced)

private:
    bool requireUpscalerEnabled();
    const GameInfo* selectedGame() const;
    GameInfo* findGame(uint32_t appid);
    void setStatus(StatusLine::Kind k, const std::string& text);
    void post(std::function<void()> work);
    void postResult(std::function<void()> apply);
    void drainResults();
    void writeLiveNow();
    void refreshTelemetry(double nowMs);
    void refreshCompositorLease(double nowMs, bool force = false);
    void refreshGazeBroker(double nowMs);
    const LiveConfig& activeSceneLiveCached(uint32_t activeAppId, double nowMs);
    void captureStockVideoIfNeeded(ProfilesDb& db, uint32_t appid);
    void restoreStockVideoIfRecorded(ProfilesDb& db, uint32_t appid);
    void syncValveSharpeningForApp(ProfilesDb& db, uint32_t appid, const LiveConfig& live);
    void noteAppLaunched(uint32_t appid, uint64_t epochSec = 0ULL);
    void tickBugReport(double nowMs);
    void finalizeBugReportSyncOnExit();

    // Panel sections
    void drawBackground(Ui& ui);
    void drawHeader(Ui& ui, const Rect& r);
    void drawLibrary(Ui& ui, const Rect& r);
    void drawGameHeader(Ui& ui, const Rect& r);
    void drawPresets(Ui& ui, const Rect& r);
    float liveCardHeight() const;
    float nextLaunchCardHeight() const;
    void drawLive(Ui& ui, const Rect& r);
    void drawNextLaunch(Ui& ui, const Rect& r);
    void drawFlatPresets(Ui& ui, const Rect& r);
    void drawFlatTheaterPanel(Ui& ui, const Rect& r);
    void drawSettingsPage(Ui& ui, const Rect& r);
    void drawToast(Ui& ui);
    void drawTooltip(Ui& ui);

    // Widgets
    int segmented(Ui& ui, const std::string& id, const Rect& r, const std::vector<std::string>& labels, int selected,
                  bool enabled = true, uint32_t disabledMask = 0);
    bool toggle(Ui& ui, const std::string& id, const Rect& r, bool on, bool enabled = true);
    bool slider(Ui& ui, const std::string& id, const Rect& r, double& value, double lo, double hi, double step,
                bool enabled, bool& released);
    bool button(Ui& ui, const std::string& id, const Rect& r, const std::string& label, bool primary, bool enabled = true,
                bool spinning = false);
    void card(Ui& ui, const Rect& r, const std::string& title, const std::string& hint);
    void rowLabel(Ui& ui, const Rect& r, const std::string& text);
    void rowLabelInfo(Ui& ui, const std::string& id, const Rect& r, const std::string& text,
                      const std::string& tipTitle, const std::string& tipBody);
    void rightLabelInfo(Ui& ui, const std::string& id, const Rect& r, const std::string& text, Color col,
                        const std::string& tipTitle, const std::string& tipBody);

    HudPaths paths_;
    SteamVrBridge* vr_;
    LaunchOptionsClient* lo_;
    ServiceControlClient* svc_ = nullptr;
    ReleaseUpdateClient* updater_ = nullptr;
    ProfilesDb db_;
    JobRunner jobs_;
    std::mutex resultsMu_;
    std::vector<std::function<void()>> results_;

    bool settingsOpen_ = false;
    bool autoStart_ = true;
    bool autoStartBusy_ = false;
    bool autoUpdate_ = false;
    bool unloadRequested_ = false;
    bool restartIntoUpdate_ = false;
    std::string updatedBinaryPath_;
    std::string githubRepo_ = kDefaultGithubRepo;
    UpdateState updateState_ = UpdateState::Idle;
    GithubReleaseInfo latestRelease_{};
    std::string updateError_;

    bool startupBugReportVerifiedOff_ = false;
    bool bugReportActive_ = false;
    bool bugReportBusy_ = false;
    bool bugReportSkipSysCmds_ = false;
    double bugReportStartMs_ = -1e9;
    double bugReportLastSampleMs_ = -1e9;
    CompositorSample bugReportCompPrev_{};
    BugReportSessionMeta bugReportMeta_{};
    std::vector<uint32_t> bugReportSeenPids_;
    std::string lastBugReportZip_;
    size_t lastBugReportBytes_ = 0;
    bool lastBugReportRecovered_ = false;
    std::string bugReportError_;

    std::vector<GameInfo> games_;
    bool discovering_ = false;
    bool discoveredOnce_ = false;
    void observeBeatSaberSceneTransition(uint32_t active);
    uint32_t selected_ = 0;
    uint32_t activeAppId_ = 0;
    bool beatSaberSceneActive_ = false;
    std::string pendingBsExitBackup_;
    uint32_t lastAutoSelected_ = 0;
    uint32_t lastNotedFlatAppId_ = 0;
    LiveConfig live_;
    bool liveFromAppFile_ = false;
    int targetPx_ = 3024;
    int hz_ = 90;
    bool hasResOverride_ = false;
    bool enableBusy_ = false;
    bool launchBusy_ = false;
    uint32_t launchLockAppId_ = 0;
    double launchLockUntilMs_ = -1e9;
    bool launchSawRunning_ = false;
    bool launchMinimizePending_ = false;
    uint32_t launchMinimizeAppId_ = 0;
    bool launchMinimizeFlat_ = false;
    double launchMinimizeAtMs_ = -1e9;
    bool liveDirty_ = false;
    double lastLiveWriteMs_ = -1e9;
    double nowMs_ = 0.0;
    uint32_t affinityTrackAppId_ = 0;
    double affinityTrackStartMs_ = -1e9;
    double affinityTrackNextMs_ = -1e9;
    bool leasePublishedActive_ = false;
    uint8_t lastLeaseAlgo_ = 0;
    double lastLeaseWriteMs_ = -1e9;
    uint64_t gazeBrokerSeq_ = 0;
    uint64_t lastBrokerSampleNs_ = 0ULL;
    bool lastBrokerValid_ = false;
    double lastGazeBrokerMs_ = -1e9;
    bool fastGazeNeeded_ = false;
    uint32_t bgCacheAppId_ = 0;
    uint64_t bgCacheMtimeNs_ = 0;
    double bgCacheLastStatMs_ = -1e9;
    LiveConfig bgCacheLive_;

    double listScroll_ = 0.0;
    double listScrollTarget_ = 0.0;
    double rightScroll_ = 0.0;
    double rightScrollTarget_ = 0.0;
    bool advanced_ = false;
    bool revealAdvanced_ = false;
    struct Tooltip {
        bool show = false;
        Rect anchor;
        std::string title, text;
    } tooltip_;

    LayerTelemetry layerTelem_;
    SfFlatConfig flatLive_;
    FlatLayerTelemetry flatTelem_;
    FlatSessionManager flatSessions_;
    HwTelemetry hw_;
    CompositorSample compPrev_;
    CompositorRates rates_;
    float displayHz_ = 0.0f;
    double lastTelemetryMs_ = -1e9;

    struct PerfSample {
        float fps = 0.0f;
        float gpuMs = 0.0f;
        float reprojPct = 0.0f;
        bool dropped = false;
    };
    bool perfOverlay_ = false;
    double lastPerfTickMs_ = -1e9;
    CompositorSample perfPrev_;
    CompositorRates perfRates_;
    std::deque<PerfSample> perfHistory_;

    StatusLine status_;
};

// Restores all tracked and discovered VR games back to 100% stock LaunchOptions, SteamVR settings
// (via OpenVR IPC when running + direct steamvr.vrsettings JSON fallback when SteamVR is closed),
// and stock game config files (removing sf_vr_boost.cfg, hooks, and restoring archived config.cfg cvars).
bool restoreAllAppsToStock(const HudPaths& paths, SteamVrBridge* vr, LaunchOptionsClient* lo, std::string& report);

}  // namespace sfhud
