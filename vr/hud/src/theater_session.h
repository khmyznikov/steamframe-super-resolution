// Independent SteamVR Theater session & 100 Hz gaze broker for flat (non-VR) Vulkan games.
// Completely decoupled from VR scene lifecycle (activeSceneAppId / compositor_lease / OpenXR gaze_broker).
#pragma once

#include <cstdint>
#include <map>
#include <string>

#include "core/flat_config.h"
#include "core/theater_geometry.h"
#include "core/theater_session.h"
#include "model.h"

namespace sfhud {

class SteamVrBridge;

struct TheaterOverlaySample {
    bool poseValid = false;
    bool gazeValid = false;
    bool overlayVisible = false;
    bool layer1Visible = false;
    bool mappingValid = false;
    bool independentRaw = false;
    bool isHeld = false;
    bool eyeValid[2] = {false, false};
    uint32_t sensorSeq = 0u;
    uint32_t overlayAppId = 0u;
    uint32_t overlayTexW = 0u, overlayTexH = 0u;
    uint32_t layer1TexW = 0u, layer1TexH = 0u;
    uint32_t calibEpoch = 1u;
    uint32_t baselineGen = 0u;
    uint32_t usercalSolves = 0u;
    uint8_t confidencePct = 90u;
    uint64_t sampleMonoNs = 0ULL;
    float protectionMarginDeg = 1.0f;
    float valveDiscrepancyDeg = 0.0f;
    float usercalClickRmsDeg = 0.0f;
    float usercalRotL[3] = {0.0f, 0.0f, 0.0f};
    float usercalRotR[3] = {0.0f, 0.0f, 0.0f};
    float cleanRotL[3] = {0.0f, 0.0f, 0.0f};
    float cleanRotR[3] = {0.0f, 0.0f, 0.0f};
    float cleanGain[2] = {1.0f, 1.0f};
    std::string overlayKey;
    float rawLeftNdc[2] = {0.0f, 0.0f};
    float rawRightNdc[2] = {0.0f, 0.0f};
    float gazeGameUV[2] = {0.5f, 0.5f};
    float eyeOrigin[3] = {0.0f, 0.0f, 0.0f};
    float gazeDir[3] = {0.0f, 0.0f, -1.0f};
    float screenOrigin[3] = {0.0f, 0.0f, 0.0f};
    float screenAxisU[3] = {1.0f, 0.0f, 0.0f};
    float screenAxisV[3] = {0.0f, -1.0f, 0.0f};
    float contentRect[4] = {0.0f, 0.0f, 1.0f, 1.0f};
};

struct FlatLayerTelemetry {
    bool valid = false;
    double ageSec = 1e9;
    uint32_t appid = 0u;
    uint32_t pid = 0u;
    std::string mode;
    std::string reason;
    bool enabled = false;
    bool debug = false;
    bool vrsCapable = false;
    bool applicationVrs = false;
    bool gpl = false;
    uint32_t swapW = 0u, swapH = 0u;
    uint32_t sceneW = 0u, sceneH = 0u;
    uint32_t rateW = 0u, rateH = 0u;
    uint32_t fpsLimit = 0u;
    double presentFps = 0.0;
    double gpuMs = 0.0;
    double gazeAgeMs = 0.0;
    double cpuMapUs = 0.0;
    uint64_t renderingInstances = 0ULL;
    uint64_t selectedInstances = 0ULL;
    uint64_t secondaryInstances = 0ULL;
    uint64_t mapUploads = 0ULL;
    uint64_t debugRingDraws = 0ULL;
    uint64_t neutralFallbacks = 0ULL;
    double cov1x1 = 1.0;
    double cov2x2 = 0.0;
    double cov4x4 = 0.0;
};

SfFlatConfig readFlatLiveConfig(const HudPaths& paths, uint32_t appid);
bool writeFlatLiveConfig(const HudPaths& paths, uint32_t appid, const SfFlatConfig& cfg, std::string* err = nullptr);
std::string formatFlatLiveIni(const SfFlatConfig& cfg);
FlatLayerTelemetry readFlatLayerTelemetry(const HudPaths& paths, uint32_t appid);
FlatLayerTelemetry readNewestFlatLayerTelemetry(const HudPaths& paths, double maxAgeSec = 4.0);

class FlatSessionManager {
public:
    FlatSessionManager() = default;
    ~FlatSessionManager();

    FlatSessionManager(const FlatSessionManager&) = delete;
    FlatSessionManager& operator=(const FlatSessionManager&) = delete;

    // Polls active flat game handshakes (4 Hz discovery, 100 Hz gaze publishing when active).
    void tick(double nowMs, const HudPaths& paths, const ProfilesDb& db, SteamVrBridge* vr);

    // Immediately revokes any mapped gaze_<nonce>.bin for `appid` (sets flags=0 -> pending CBs go 1x1).
    void revokeApp(const HudPaths& paths, uint32_t appid);
    void resetTrackingState();
    void closeAll();

    bool hasActiveSession() const { return active_.valid; }
    bool needsFastPoll() const {
        return active_.valid && active_.cfg.enabled &&
               (active_.cfg.mode == SF_FLAT_MODE_THEATER_VRS || active_.cfg.upscale != 0u);
    }
    uint32_t activeFlatAppId() const { return active_.valid ? active_.appid : 0u; }
    uint32_t activeFlatPid() const { return active_.valid ? active_.pid : 0u; }
    const TheaterOverlaySample& lastOverlaySample() const { return lastSample_; }

private:
    struct ActiveMapping {
        bool valid = false;
        uint32_t appid = 0u;
        uint32_t pid = 0u;
        uint64_t nonce = 0ULL;
        uint64_t swapchainGen = 0ULL;
        uint32_t width = 0u;
        uint32_t height = 0u;
        bool syntheticTest = false;
        int shmFd = -1;
        SfTheaterGazePacket* shmPtr = nullptr;
        SfFlatConfig cfg{};
        uint32_t cfgGen = 1u;
        uint32_t mapGen = 1u;
        uint32_t lastCalibEpoch = 0u;
        uint32_t lastBaselineGen = 0u;
        uint32_t lastSensorSeq = 0u;
        uint8_t lastEyeMask = 0u;
        bool hasPrevGaze = false;
        uint64_t prevGazeNs = 0ULL;
        uint64_t lastSampleMonoNs = 0ULL;
        float prevGazeDir[3] = {0.0f, 0.0f, -1.0f};
        float velVec[3] = {0.0f, 0.0f, 0.0f};
        float smoothSpeedDegS = 0.0f;
        float saccadeBoostDeg = 0.0f;
        bool hasHeldSample = false;
        uint64_t lastValidHoldNs = 0ULL;
        TheaterOverlaySample heldSample{};
        std::string appDir;
        double lastDiagWriteMs = -1e9;
    };

    void closeActive();
    void discoverActiveSession(const HudPaths& paths, const ProfilesDb& db, SteamVrBridge* vr);
    void publishGazeTick(double nowMs, const HudPaths& paths, SteamVrBridge* vr);
    void syncTheaterCompositorLease(double nowMs, const HudPaths& paths, bool overlayVisible);

    ActiveMapping active_{};
    TheaterOverlaySample lastSample_{};
    HudPaths lastPaths_{};
    bool hasLastPaths_ = false;
    bool theaterLeaseActive_ = false;
    uint8_t lastThUpscale_ = 0u;
    uint8_t lastThSharp_ = 1u;
    bool lastThFxaa_ = true;
    bool lastThHud_ = false;
    double lastThLeaseWriteMs_ = -1e9;
    double lastDiscoveryMs_ = -1e9;
    double lastGazePublishMs_ = -1e9;
    double lastCfgReloadMs_ = -1e9;
};

}  // namespace sfhud
