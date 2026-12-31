// OpenVR runtime glue: dlopen(libopenvr_api.so) + VR_InitInternal2 + C FnTable interfaces, compositor
// environment import (same pattern as scripts/sf_vr_lepton.py::set_steamvr_app_video) and ABI verification.
#pragma once

#include <map>
#include <string>
#include <vector>

#include "hud_app.h"
#include "openvr_min.h"
#include "vk_loader.h"
#include "../../core/trusted_gaze.h"

namespace sfhud {

inline constexpr const char* kDefaultOpenVrLib = "/opt/steamvr/bin/linuxarm64/libopenvr_api.so";
inline constexpr const char* kDefaultOpenVrApiJson = "/opt/steamvr/tools/hellovr_vulkan_linux/src/openvr/headers/openvr_api.json";
inline constexpr const char* kAppKey = "steamframe.sf_vr_hud";
inline constexpr const char* kOverlayKey = "steamframe.sf_vr_hud.flyout";
inline constexpr const char* kPerfOverlayKey = "steamframe.sf_vr_hud.perf_bar";
inline constexpr const char* kImportedEnvKeys[] = {"VR_OVERRIDE", "OPENVR_CONFIG_PATH", "XDG_RUNTIME_DIR", "STEAM_RUNTIME",
                                                   "LD_LIBRARY_PATH", "PATH", "HOME"};

// Incremental state parser for SteamVR's `Steam/logs/eyetracking.txt` (`Usercal solve` + `Usercal terms`).
// Allows exact closed-form inversion (`sfUndoValveUsercal`) of live `Usercal` poisoning while tracking a
// corroborated per-eye `SfValveStereoUsercal` baseline (`rotDeg[0..2]` + post-rotation gain `k`).
struct EyeTrackingLogState {
    static constexpr uint32_t kCleanCap = 32u;

    int                  logPid                = -1;
    bool                 hasStartupBanner      = false;
    bool                 hmdOffSeen            = false;
    bool                 pendingPhysicalRewear = false;
    bool                 pendingBadClick       = false;
    bool                 awaitingTerms         = false;
    uint32_t             solveHoldFrames       = 0u;
    float                lastLiveStepDeg       = 0.0f;
    SfValveStereoUsercal live{};
    SfValveStereoUsercal prevLive{};

    SfValveEyeUsercal    cleanEyeRing[2][kCleanCap]{};
    float                cleanAlphaRad[kCleanCap]{};
    float                cleanBetaRad[kCleanCap]{};
    uint32_t             cleanCount            = 0u;
    uint32_t             cleanHead             = 0u;
    bool                 hasCleanMedian        = false;
    bool                 hasCleanBaseline      = false;
    uint32_t             baselineGen           = 0u;
    float                medianAlphaRad        = 0.0f;
    float                medianBetaRad         = 0.0f;
    SfValveStereoUsercal cleanBaseline{};

    // Multi-solve corroborated passive recovery when stale outliers remain in Valve's 7-slot click ring:
    uint32_t             recoveryStreak        = 0u;
    SfValveStereoUsercal prevRecoveryCand{};
    SfValveStereoUsercal recoveryBuf[3]{};

    void resetCleanState() {
        cleanCount       = 0u;
        cleanHead        = 0u;
        hasCleanMedian   = false;
        hasCleanBaseline = false;
        medianAlphaRad   = 0.0f;
        medianBetaRad    = 0.0f;
        cleanBaseline    = SfValveStereoUsercal{};
        recoveryStreak   = 0u;
        prevRecoveryCand = SfValveStereoUsercal{};
        ++baselineGen;
    }

    void resetForNewFile() {
        logPid                = -1;
        hasStartupBanner      = false;
        hmdOffSeen            = false;
        pendingPhysicalRewear = false;
        pendingBadClick       = false;
        awaitingTerms         = false;
        solveHoldFrames       = 0u;
        lastLiveStepDeg       = 0.0f;
        live                  = SfValveStereoUsercal{};
        prevLive              = SfValveStereoUsercal{};
        resetCleanState();
    }

    void admitCleanSolve(const SfValveStereoUsercal& solved);
    void ingestLine(const std::string& line);
    void ingestText(const std::string& chunk);
};

class OpenVrRuntime : public SteamVrBridge {
public:
    ~OpenVrRuntime() override;
    bool load(const std::string& libPath, std::string& err);
    bool init(ovr::EVRApplicationType type, std::string& err);
    void shutdown();
    bool interfaceVersionValid(const char* version) const;

    // SteamVrBridge
    bool connected() const override { return initialized_; }
    bool setAppInt(uint32_t appid, const char* key, int value, std::string& err) override;
    bool getAppInt(uint32_t appid, const char* key, int& value) override;
    bool removeAppKey(uint32_t appid, const char* key, std::string& err) override;
    bool sampleEyeGaze(float outLeftNdc[2], float outRightNdc[2]) override;
    bool sampleTrustedEyeGaze(TrustedGazeObservation& out) override;
    bool sampleTheaterOverlay(uint32_t appid, TheaterOverlaySample& out) override;
    void invalidateTheaterCalibration() override;
    void onTrackingUniverseReset() override;
    void onIpdChanged() override;
    uint32_t activeSceneAppId() override;
    uint32_t activeScenePid() override;
    bool launchApp(uint32_t appid, std::string& err) override;
    bool setAutoLaunch(bool enable, std::string& err) override;
    void hideDashboardOverlay() override;
    bool sampleCompositor(CompositorSample& out) override;
    float displayHz() override;

    void setMainOverlayHandle(ovr::VROverlayHandle_t h) { mainOverlay_ = h; }
    void setHudTabVisible(bool v) { hudTabVisible_ = v; }
    std::vector<std::string> vulkanInstanceExtensions();
    std::vector<std::string> vulkanDeviceExtensions(VkPhysicalDevice phys);
    VkPhysicalDevice outputDevice(VkInstance instance);
    std::string overlayErrorName(ovr::EVROverlayError e);

    struct {
        ovr::fn::CreateOverlay CreateOverlay = nullptr;
        ovr::fn::CreateDashboardOverlay CreateDashboardOverlay = nullptr;
        ovr::fn::FindOverlay FindOverlay = nullptr;
        ovr::fn::DestroyOverlay DestroyOverlay = nullptr;
        ovr::fn::SetOverlayAlpha SetOverlayAlpha = nullptr;
        ovr::fn::SetOverlayTexture SetOverlayTexture = nullptr;
        ovr::fn::SetOverlayFromFile SetOverlayFromFile = nullptr;
        ovr::fn::SetOverlayInputMethod SetOverlayInputMethod = nullptr;
        ovr::fn::SetOverlayMouseScale SetOverlayMouseScale = nullptr;
        ovr::fn::GetOverlayMouseScale GetOverlayMouseScale = nullptr;
        ovr::fn::SetOverlayFlag SetOverlayFlag = nullptr;
        ovr::fn::SetOverlaySortOrder SetOverlaySortOrder = nullptr;
        ovr::fn::SetOverlayWidthInMeters SetOverlayWidthInMeters = nullptr;
        ovr::fn::GetOverlayWidthInMeters GetOverlayWidthInMeters = nullptr;
        ovr::fn::GetOverlayTexelAspect GetOverlayTexelAspect = nullptr;
        ovr::fn::GetOverlayCurvature GetOverlayCurvature = nullptr;
        ovr::fn::GetOverlayTextureBounds GetOverlayTextureBounds = nullptr;
        ovr::fn::GetOverlayTransformType GetOverlayTransformType = nullptr;
        ovr::fn::GetOverlayTransformAbsolute GetOverlayTransformAbsolute = nullptr;
        ovr::fn::SetOverlayTransformTrackedDeviceRelative SetOverlayTransformTrackedDeviceRelative = nullptr;
        ovr::fn::GetTransformForOverlayCoordinates GetTransformForOverlayCoordinates = nullptr;
        ovr::fn::ComputeOverlayIntersection ComputeOverlayIntersection = nullptr;
        ovr::fn::GetOverlayTextureSize GetOverlayTextureSize = nullptr;
        ovr::fn::ShowOverlay ShowOverlay = nullptr;
        ovr::fn::HideOverlay HideOverlay = nullptr;
        ovr::fn::IsOverlayVisible IsOverlayVisible = nullptr;
        ovr::fn::IsDashboardVisible IsDashboardVisible = nullptr;
        ovr::fn::PollNextOverlayEvent PollNextOverlayEvent = nullptr;
        ovr::fn::GetOverlayErrorNameFromEnum GetOverlayErrorNameFromEnum = nullptr;
        ovr::fn::AddApplicationManifest AddApplicationManifest = nullptr;
        ovr::fn::RemoveApplicationManifest RemoveApplicationManifest = nullptr;
        ovr::fn::LaunchApplication LaunchApplication = nullptr;
        ovr::fn::IdentifyApplication IdentifyApplication = nullptr;
        ovr::fn::SetApplicationAutoLaunch SetApplicationAutoLaunch = nullptr;
        ovr::fn::GetCurrentSceneProcessId GetCurrentSceneProcessId = nullptr;
        ovr::fn::GetApplicationKeyByProcessId GetApplicationKeyByProcessId = nullptr;
        ovr::fn::SetInt32 SetInt32 = nullptr;
        ovr::fn::GetInt32 GetInt32 = nullptr;
        ovr::fn::GetFloat GetFloat = nullptr;
        ovr::fn::RemoveKeyInSection RemoveKeyInSection = nullptr;
        bool (*GetEyeTrackedFoveationCenter026)(ovr::HmdVector2_t*, ovr::HmdVector2_t*) = nullptr;
        ovr::fn::GetFrameTiming GetFrameTiming = nullptr;
        ovr::fn::GetCumulativeStats GetCumulativeStats = nullptr;
        ovr::fn::GetVulkanInstanceExtensionsRequired GetVulkanInstanceExtensionsRequired = nullptr;
        ovr::fn::GetVulkanDeviceExtensionsRequired GetVulkanDeviceExtensionsRequired = nullptr;
        ovr::fn::GetProjectionMatrix GetProjectionMatrix = nullptr;
        ovr::fn::GetEyeToHeadTransform GetEyeToHeadTransform = nullptr;
        ovr::fn::GetDeviceToAbsoluteTrackingPose GetDeviceToAbsoluteTrackingPose = nullptr;
        ovr::fn::GetOutputDevice GetOutputDevice = nullptr;
        ovr::fn::GetFloatTrackedDeviceProperty GetFloatTrackedDeviceProperty = nullptr;
        ovr::fn::PollNextEvent PollNextEvent = nullptr;
        ovr::fn::AcknowledgeQuit_Exiting AcknowledgeQuit_Exiting = nullptr;
    } fn;

private:
    bool sampleTrustedEyeGazeInternal(TrustedGazeObservation& out, bool forTheaterScreen, bool allowLearning);
    bool syncEyeTrackingLog(uint64_t nowMonoNs);
    bool ensureEyeTransformsCached();
    bool ensureEyeServerMmap(uint64_t nowMonoNs);
    void closeEyeServerMmap();
    bool sampleValveEyeGazeRaw(float outLeftNdc[2], float outRightNdc[2]);

    void* lib_ = nullptr;
    ovr::fn::VR_InitInternal2 initInternal2_ = nullptr;
    ovr::fn::VR_InitInternal initInternal_ = nullptr;
    ovr::fn::VR_ShutdownInternal shutdownInternal_ = nullptr;
    ovr::fn::VR_GetGenericInterface getGenericInterface_ = nullptr;
    ovr::fn::VR_IsInterfaceVersionValid isInterfaceVersionValid_ = nullptr;
    ovr::VROverlayHandle_t mainOverlay_ = 0;
    bool hudTabVisible_ = false;
    bool initialized_ = false;
    bool triedSys026_ = false;
    bool eyeCalibCached_ = false;
    float cachedIpdM_ = 0.063f;
    ovr::HmdMatrix44_t eyeProj_[2]{};
    ovr::HmdMatrix34_t eyeToHead_[2]{};
    const void* eyeServerPtr_ = nullptr;
    size_t eyeServerLen_ = 0;
    uint64_t eyeServerIno_ = 0;
    uint64_t lastEyeMmapProbeNs_ = 0;
    uint64_t lastFreshEyeSampleNs_ = 0;
    uint64_t lastValidBlinkHoldNs_ = 0;
    uint64_t lastValidVrBlinkHoldNs_ = 0;
    uint32_t lastUnpoisonedSeq_ = 0;
    uint32_t solveHoldActiveSeq_ = 0;
    uint32_t lastAppliedBaselineGen_ = 0;
    TrustedGazeObservation lastValidTrustedObs_{};
    TrustedGazeObservation lastValidVrObs_{};
    EyeTrackingLogState eyeLogState_{};
    std::string eyeLogPath_;
    uint64_t eyeLogIno_ = 0;
    off_t eyeLogOffset_ = 0;
    uint64_t lastEyePidProbeNs_ = 0;
    int cachedRunningEtPid_ = -1;
    float lastTheaterDistM_ = 0.0f;
    uint64_t lastTheaterDistNs_ = 0;
    SfPoseHistoryRing poseRing_{};
    SfPassiveEyeCalibrator passiveEyeCalib_{};
    ovr::VROverlayHandle_t cachedTheaterHandle_ = 0;
    std::string cachedTheaterKey_;
    bool basisValid_ = false;
    double lastBasisSampleMs_ = -1e9;
    float cachedRightUnit_[3] = {1.0f, 0.0f, 0.0f};
    float cachedUpUnit_[3] = {0.0f, 1.0f, 0.0f};
    float cachedNormal_[3] = {0.0f, 0.0f, 1.0f};
    float cachedPlaneOrigin_[3] = {0.0f, 0.0f, 0.0f};
    float cachedWidthM_ = 0.0f;
    float cachedHeightM_ = 0.0f;
};

int findProcessByComm(const std::string& comm);
std::map<std::string, std::string> readProcEnviron(int pid);
// Copies VR_OVERRIDE / OPENVR_CONFIG_PATH / XDG_RUNTIME_DIR / STEAM_RUNTIME / LD_LIBRARY_PATH / PATH / HOME from the
// running vrcompositor. Returns false when vrcompositor is not running. *ldChanged reports LD_LIBRARY_PATH changes.
bool importCompositorEnvironment(bool* ldChanged = nullptr);
// Cross-checks the pinned FnTable method orders against a runtime openvr_api.json. Returns a human report.
std::string verifyAbiAgainstJson(const std::string& jsonPath, bool& ok);
std::string buildVrManifest(const std::string& binaryPath, const std::string& iconPath);

}  // namespace sfhud
