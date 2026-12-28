#include "vr_runtime.h"

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <iterator>

#include "json.h"
#include "util.h"

namespace sfhud {

OpenVrRuntime::~OpenVrRuntime() { shutdown(); }

bool OpenVrRuntime::load(const std::string& libPath, std::string& err) {
    lib_ = dlopen(libPath.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!lib_) {
        err = std::string("dlopen ") + libPath + ": " + dlerror();
        return false;
    }
    initInternal2_ = reinterpret_cast<ovr::fn::VR_InitInternal2>(dlsym(lib_, "VR_InitInternal2"));
    initInternal_ = reinterpret_cast<ovr::fn::VR_InitInternal>(dlsym(lib_, "VR_InitInternal"));
    shutdownInternal_ = reinterpret_cast<ovr::fn::VR_ShutdownInternal>(dlsym(lib_, "VR_ShutdownInternal"));
    getGenericInterface_ = reinterpret_cast<ovr::fn::VR_GetGenericInterface>(dlsym(lib_, "VR_GetGenericInterface"));
    isInterfaceVersionValid_ = reinterpret_cast<ovr::fn::VR_IsInterfaceVersionValid>(dlsym(lib_, "VR_IsInterfaceVersionValid"));
    if ((!initInternal2_ && !initInternal_) || !shutdownInternal_ || !getGenericInterface_) {
        err = "libopenvr_api.so lacks VR_InitInternal/VR_ShutdownInternal/VR_GetGenericInterface";
        return false;
    }
    return true;
}

bool OpenVrRuntime::interfaceVersionValid(const char* version) const {
    return isInterfaceVersionValid_ ? isInterfaceVersionValid_(version) : true;
}

bool OpenVrRuntime::init(ovr::EVRApplicationType type, std::string& err) {
    ovr::EVRInitError e = ovr::VRInitError_None;
    if (initInternal2_) initInternal2_(&e, type, nullptr);
    else initInternal_(&e, type);
    if (e != ovr::VRInitError_None) {
        err = strfmt("VR_InitInternal failed with EVRInitError=%d", static_cast<int>(e));
        return false;
    }
    initialized_ = true;
    auto table = [&](const char* version) -> void* {
        ovr::EVRInitError ie = ovr::VRInitError_None;
        void* t = getGenericInterface_((std::string("FnTable:") + version).c_str(), &ie);
        if (!t || ie != ovr::VRInitError_None) {
            err += strfmt("%sVR_GetGenericInterface(FnTable:%s) failed: %d", err.empty() ? "" : "; ", version, static_cast<int>(ie));
            return nullptr;
        }
        return t;
    };
    void* overlay = table(ovr::kIVROverlayVersion);
    void* apps = table(ovr::kIVRApplicationsVersion);
    void* settings = table(ovr::kIVRSettingsVersion);
    void* compositor = table(ovr::kIVRCompositorVersion);
    void* system = table(ovr::kIVRSystemVersion);
    if (!overlay || !apps || !settings || !system) {
        shutdown();
        return false;
    }
    using ovr::kIVROverlayMethods;
    using ovr::kIVRApplicationsMethods;
    using ovr::kIVRSettingsMethods;
    using ovr::kIVRCompositorMethods;
    using ovr::kIVRSystemMethods;
#define SLOT(tbl, names, name) fn.name = ovr::fnSlot<ovr::fn::name>(tbl, names, #name)
    SLOT(overlay, kIVROverlayMethods, CreateOverlay);
    SLOT(overlay, kIVROverlayMethods, CreateDashboardOverlay);
    SLOT(overlay, kIVROverlayMethods, FindOverlay);
    SLOT(overlay, kIVROverlayMethods, DestroyOverlay);
    SLOT(overlay, kIVROverlayMethods, SetOverlayAlpha);
    SLOT(overlay, kIVROverlayMethods, SetOverlayTexture);
    SLOT(overlay, kIVROverlayMethods, SetOverlayFromFile);
    SLOT(overlay, kIVROverlayMethods, SetOverlayInputMethod);
    SLOT(overlay, kIVROverlayMethods, SetOverlayMouseScale);
    SLOT(overlay, kIVROverlayMethods, GetOverlayMouseScale);
    SLOT(overlay, kIVROverlayMethods, SetOverlayFlag);
    SLOT(overlay, kIVROverlayMethods, SetOverlaySortOrder);
    SLOT(overlay, kIVROverlayMethods, SetOverlayWidthInMeters);
    SLOT(overlay, kIVROverlayMethods, GetOverlayWidthInMeters);
    SLOT(overlay, kIVROverlayMethods, GetOverlayTexelAspect);
    SLOT(overlay, kIVROverlayMethods, GetOverlayCurvature);
    SLOT(overlay, kIVROverlayMethods, GetOverlayTextureBounds);
    SLOT(overlay, kIVROverlayMethods, GetOverlayTransformType);
    SLOT(overlay, kIVROverlayMethods, GetOverlayTransformAbsolute);
    SLOT(overlay, kIVROverlayMethods, SetOverlayTransformTrackedDeviceRelative);
    SLOT(overlay, kIVROverlayMethods, GetTransformForOverlayCoordinates);
    SLOT(overlay, kIVROverlayMethods, ComputeOverlayIntersection);
    SLOT(overlay, kIVROverlayMethods, GetOverlayTextureSize);
    SLOT(overlay, kIVROverlayMethods, ShowOverlay);
    SLOT(overlay, kIVROverlayMethods, HideOverlay);
    SLOT(overlay, kIVROverlayMethods, IsOverlayVisible);
    SLOT(overlay, kIVROverlayMethods, PollNextOverlayEvent);
    SLOT(overlay, kIVROverlayMethods, GetOverlayErrorNameFromEnum);
    SLOT(apps, kIVRApplicationsMethods, AddApplicationManifest);
    SLOT(apps, kIVRApplicationsMethods, RemoveApplicationManifest);
    SLOT(apps, kIVRApplicationsMethods, LaunchApplication);
    SLOT(apps, kIVRApplicationsMethods, IdentifyApplication);
    SLOT(apps, kIVRApplicationsMethods, SetApplicationAutoLaunch);
    SLOT(apps, kIVRApplicationsMethods, GetCurrentSceneProcessId);
    SLOT(apps, kIVRApplicationsMethods, GetApplicationKeyByProcessId);
    SLOT(settings, kIVRSettingsMethods, SetInt32);
    SLOT(settings, kIVRSettingsMethods, GetInt32);
    SLOT(settings, kIVRSettingsMethods, GetFloat);
    SLOT(settings, kIVRSettingsMethods, RemoveKeyInSection);
    SLOT(system, kIVRSystemMethods, GetProjectionMatrix);
    SLOT(system, kIVRSystemMethods, GetEyeToHeadTransform);
    SLOT(system, kIVRSystemMethods, GetDeviceToAbsoluteTrackingPose);
    SLOT(system, kIVRSystemMethods, GetOutputDevice);
    SLOT(system, kIVRSystemMethods, GetFloatTrackedDeviceProperty);
    SLOT(system, kIVRSystemMethods, PollNextEvent);
    SLOT(system, kIVRSystemMethods, AcknowledgeQuit_Exiting);
    triedSys026_ = false;
    invalidateTheaterCalibration();
    fn.GetEyeTrackedFoveationCenter026 = nullptr;
    if (compositor) {
        SLOT(compositor, kIVRCompositorMethods, GetFrameTiming);
        SLOT(compositor, kIVRCompositorMethods, GetCumulativeStats);
        SLOT(compositor, kIVRCompositorMethods, GetVulkanInstanceExtensionsRequired);
        SLOT(compositor, kIVRCompositorMethods, GetVulkanDeviceExtensionsRequired);
    }
#undef SLOT
    err.clear();
    return true;
}

void OpenVrRuntime::shutdown() {
    if (initialized_ && shutdownInternal_) shutdownInternal_();
    initialized_ = false;
}

bool OpenVrRuntime::setAppInt(uint32_t appid, const char* key, int value, std::string& err) {
    if (!initialized_ || !fn.SetInt32) {
        err = "SteamVR not connected";
        return false;
    }
    ovr::EVRSettingsError e = ovr::VRSettingsError_None;
    fn.SetInt32(strfmt("steam.app.%u", appid).c_str(), key, value, &e);
    if (e != ovr::VRSettingsError_None) {
        err = strfmt("IVRSettings::SetInt32 EVRSettingsError=%d", static_cast<int>(e));
        return false;
    }
    return true;
}

bool OpenVrRuntime::getAppInt(uint32_t appid, const char* key, int& value) {
    if (!initialized_ || !fn.GetInt32) return false;
    std::string sec = strfmt("steam.app.%u", appid);
    ovr::EVRSettingsError e = ovr::VRSettingsError_None;
    int v = fn.GetInt32(sec.c_str(), key, &e);
    if (e == ovr::VRSettingsError_None) {
        value = v;
        return true;
    }
    if (fn.GetFloat) {
        e = ovr::VRSettingsError_None;
        float f = fn.GetFloat(sec.c_str(), key, &e);
        if (e == ovr::VRSettingsError_None) {
            value = static_cast<int>(std::lround(f));
            return true;
        }
    }
    return false;
}

bool OpenVrRuntime::removeAppKey(uint32_t appid, const char* key, std::string& err) {
    if (!initialized_ || !fn.RemoveKeyInSection) {
        err = "SteamVR not connected";
        return false;
    }
    ovr::EVRSettingsError e = ovr::VRSettingsError_None;
    fn.RemoveKeyInSection(strfmt("steam.app.%u", appid).c_str(), key, &e);
    if (e != ovr::VRSettingsError_None && e != static_cast<ovr::EVRSettingsError>(2)) {
        err = strfmt("IVRSettings::RemoveKeyInSection EVRSettingsError=%d", static_cast<int>(e));
        return false;
    }
    return true;
}

bool OpenVrRuntime::sampleEyeGaze(float outLeftNdc[2], float outRightNdc[2]) {
    if (!initialized_) return false;
    if (!triedSys026_) {
        triedSys026_ = true;
        if (getGenericInterface_ && interfaceVersionValid("IVRSystem_026")) {
            ovr::EVRInitError ie26 = ovr::VRInitError_None;
            void* sys26 = getGenericInterface_("FnTable:IVRSystem_026", &ie26);
            if (sys26 && ie26 == ovr::VRInitError_None) {
                fn.GetEyeTrackedFoveationCenter026 = reinterpret_cast<bool (*)(ovr::HmdVector2_t*, ovr::HmdVector2_t*)>(
                    static_cast<void**>(sys26)[35]);
            }
        }
    }
    if (!fn.GetEyeTrackedFoveationCenter026) return false;
    ovr::HmdVector2_t l = {{0.0f, 0.0f}};
    ovr::HmdVector2_t r = {{0.0f, 0.0f}};
    if (!fn.GetEyeTrackedFoveationCenter026(&l, &r)) return false;
    if (!std::isfinite(l.v[0]) || !std::isfinite(l.v[1]) || !std::isfinite(r.v[0]) || !std::isfinite(r.v[1]) ||
        std::fabs(l.v[0]) > 1.5f || std::fabs(l.v[1]) > 1.5f ||
        std::fabs(r.v[0]) > 1.5f || std::fabs(r.v[1]) > 1.5f) {
        return false;
    }
    outLeftNdc[0]  = l.v[0]; outLeftNdc[1]  = l.v[1];
    outRightNdc[0] = r.v[0]; outRightNdc[1] = r.v[1];
    return true;
}

void OpenVrRuntime::invalidateTheaterCalibration() {
    eyeCalibCached_ = false;
    cachedTheaterHandle_ = 0;
    cachedTheaterKey_.clear();
    basisValid_ = false;
    lastBasisSampleMs_ = -1e9;
    cachedWidthM_ = 0.0f;
    cachedHeightM_ = 0.0f;
}

bool OpenVrRuntime::sampleTheaterOverlay(uint32_t appid, TheaterOverlaySample& out) {
    out = TheaterOverlaySample{};
    if (!initialized_ || !fn.FindOverlay || !fn.IsOverlayVisible || !fn.ComputeOverlayIntersection ||
        !fn.GetProjectionMatrix || !fn.GetEyeToHeadTransform || !fn.GetDeviceToAbsoluteTrackingPose) {
        return false;
    }

    // 1. Discover the target game's Gamescope theater overlay.
    //    CRITICAL: When Gamescope runs with `--virtual-connector-strategy PerAppId`, `valve.steam.desktopgame.<appid>`
    //    exists alongside an idle `valve.steam.desktopgame.0` connector. If `<appid>`'s overlay exists, NEVER fall
    //    through to `.0` when the user switches Dashboard tabs to SRL!
    ovr::VROverlayHandle_t ov = 0;
    std::string chosenKey;
    std::string appKey = strfmt("valve.steam.desktopgame.%u", appid);
    ovr::VROverlayHandle_t appHandle = 0;
    if (appid != 0u && fn.FindOverlay(appKey.c_str(), &appHandle) == ovr::VROverlayError_None && appHandle != 0) {
        if (fn.IsOverlayVisible(appHandle)) {
            ov = appHandle;
            chosenKey = appKey;
        }
    } else {
        const char* fallbacks[] = {
            "valve.steam.desktopgame",
            "valve.steam.desktopgame.0",
            "valve.steam.desktopgame.1",
            "valve.steam.desktopgame.2",
            "valve.steam.desktopgame.3",
        };
        for (const char* k : fallbacks) {
            ovr::VROverlayHandle_t h = 0;
            if (fn.FindOverlay(k, &h) == ovr::VROverlayError_None && h != 0 && fn.IsOverlayVisible(h)) {
                ov = h;
                chosenKey = k;
                break;
            }
        }
    }
    if (ov == 0) {
        if (cachedTheaterHandle_ != 0 || basisValid_) {
            // Overlay hidden (e.g. user opened SRL Dashboard tab or minimized window) -> force fresh
            // eye + screen calibration as soon as the user returns to the game!
            invalidateTheaterCalibration();
        }
        return false;
    }
    out.overlayVisible = true;
    out.overlayAppId = appid;
    out.overlayKey = chosenKey;

    const bool handleChanged = (ov != cachedTheaterHandle_ || chosenKey != cachedTheaterKey_);
    if (handleChanged) {
        eyeCalibCached_ = false;
        basisValid_ = false;
    }

    // 2. Refresh eye projection & eye-to-head transforms on first sample and after every overlay/IPD/recenter reset
    if (!eyeCalibCached_) {
        eyeProj_[0] = fn.GetProjectionMatrix(ovr::Eye_Left, 0.1f, 100.0f);
        eyeProj_[1] = fn.GetProjectionMatrix(ovr::Eye_Right, 0.1f, 100.0f);
        eyeToHead_[0] = fn.GetEyeToHeadTransform(ovr::Eye_Left);
        eyeToHead_[1] = fn.GetEyeToHeadTransform(ovr::Eye_Right);
        if (sfIsRigidMat34(eyeToHead_[0].m, 0.5f) && sfIsRigidMat34(eyeToHead_[1].m, 0.5f)) {
            eyeCalibCached_ = true;
        } else {
            return false;
        }
    }

    // 3. Query HMD standing pose at t=0.0f (matching exact timestamp of GetEyeTrackedFoveationCenter026!)
    ovr::TrackedDevicePose_t hmdPose{};
    fn.GetDeviceToAbsoluteTrackingPose(ovr::TrackingUniverseStanding, 0.0f, &hmdPose, 1);
    if (!hmdPose.bPoseIsValid || !sfIsRigidMat34(hmdPose.mDeviceToAbsoluteTracking.m)) {
        return false;
    }
    out.poseValid = true;

    float ndc[2][2] = {};
    if (!sampleEyeGaze(ndc[0], ndc[1])) {
        return false;
    }
    out.gazeValid = true;
    out.rawLeftNdc[0] = ndc[0][0];
    out.rawLeftNdc[1] = ndc[0][1];
    out.rawRightNdc[0] = ndc[1][0];
    out.rawRightNdc[1] = ndc[1][1];

    // 4. Intersect both eye rays with the Gamescope theater overlay (vergence-accurate, disparity-checked)
    struct EyeHit {
        bool valid = false;
        float pt[3] = {};
        float norm[3] = {};
        float orig[3] = {};
        float uv[2] = {};
    } eyeHits[2];

    for (int eye = 0; eye < 2; ++eye) {
        float dEye[3] = {};
        if (!sfUnprojectOpenVrEyeRay(ndc[eye][0], ndc[eye][1],
                                     eyeProj_[eye].m[0][0], eyeProj_[eye].m[1][1],
                                     eyeProj_[eye].m[0][2], eyeProj_[eye].m[1][2], dEye)) {
            continue;
        }
        float wOrig[3] = {}, wDir[3] = {};
        if (!sfTransformEyeRayToWorld(hmdPose.mDeviceToAbsoluteTracking.m, eyeToHead_[eye].m, dEye, wOrig, wDir)) {
            continue;
        }
        ovr::VROverlayIntersectionParams_t params{
            {wOrig[0], wOrig[1], wOrig[2]},
            {wDir[0], wDir[1], wDir[2]},
            ovr::TrackingUniverseStanding,
        };
        ovr::VROverlayIntersectionResults_t res{};
        if (fn.ComputeOverlayIntersection(ov, &params, &res) && res.fDistance > 0.05f && res.fDistance < 250.0f &&
            std::isfinite(res.vUVs.v[0]) && std::isfinite(res.vUVs.v[1])) {
            eyeHits[eye].valid = true;
            std::memcpy(eyeHits[eye].pt, res.vPoint.v, sizeof(eyeHits[eye].pt));
            std::memcpy(eyeHits[eye].norm, res.vNormal.v, sizeof(eyeHits[eye].norm));
            std::memcpy(eyeHits[eye].orig, wOrig, sizeof(eyeHits[eye].orig));
            std::memcpy(eyeHits[eye].uv, res.vUVs.v, sizeof(eyeHits[eye].uv));
        }
    }

    if (eyeHits[0].valid && eyeHits[1].valid) {
        // Reject implausible binocular tracking glitches (>25% horizontal or >15% vertical screen disparity)
        if (std::fabs(eyeHits[0].uv[0] - eyeHits[1].uv[0]) > 0.25f ||
            std::fabs(eyeHits[0].uv[1] - eyeHits[1].uv[1]) > 0.15f) {
            return false;
        }
    } else if (!eyeHits[0].valid && !eyeHits[1].valid) {
        return false;
    }

    float hitPt[3] = {0.0f, 0.0f, 0.0f};
    float hitNorm[3] = {0.0f, 0.0f, 0.0f};
    float uvSum[2] = {0.0f, 0.0f};
    int hits = 0;
    for (int eye = 0; eye < 2; ++eye) {
        if (!eyeHits[eye].valid) continue;
        hitPt[0] += eyeHits[eye].pt[0];
        hitPt[1] += eyeHits[eye].pt[1];
        hitPt[2] += eyeHits[eye].pt[2];
        hitNorm[0] += eyeHits[eye].norm[0];
        hitNorm[1] += eyeHits[eye].norm[1];
        hitNorm[2] += eyeHits[eye].norm[2];
        out.eyeOrigin[0] += eyeHits[eye].orig[0];
        out.eyeOrigin[1] += eyeHits[eye].orig[1];
        out.eyeOrigin[2] += eyeHits[eye].orig[2];
        uvSum[0] += eyeHits[eye].uv[0];
        uvSum[1] += eyeHits[eye].uv[1];
        ++hits;
    }

    const float invHits = 1.0f / static_cast<float>(hits);
    hitPt[0] *= invHits; hitPt[1] *= invHits; hitPt[2] *= invHits;
    hitNorm[0] *= invHits; hitNorm[1] *= invHits; hitNorm[2] *= invHits;
    const bool hasHitNorm = sfNormalize3(hitNorm);
    out.eyeOrigin[0] *= invHits;
    out.eyeOrigin[1] *= invHits;
    out.eyeOrigin[2] *= invHits;
    out.gazeDir[0] = hitPt[0] - out.eyeOrigin[0];
    out.gazeDir[1] = hitPt[1] - out.eyeOrigin[1];
    out.gazeDir[2] = hitPt[2] - out.eyeOrigin[2];
    if (!sfNormalize3(out.gazeDir)) {
        return false;
    }

    const float uOv = uvSum[0] * invHits;
    const float vOv = uvSum[1] * invHits;
    sfOverlayUvToVulkanUv(uOv, vOv, out.gazeGameUV[0], out.gazeGameUV[1]);

    // Detect window grab/move/tilt/curvature discontinuities immediately (< 4 ms latency!)
    if (basisValid_) {
        if (hasHitNorm) {
            float nDot = hitNorm[0] * cachedNormal_[0] +
                         hitNorm[1] * cachedNormal_[1] +
                         hitNorm[2] * cachedNormal_[2];
            if (nDot < 0.9985f) {  // > ~3.1 deg normal change (window moved/tilted or curved region changed)
                basisValid_ = false;
            }
        }
        // Also check distance of current hitPt from previous reconstructed tangent plane
        float dpx = (cachedPlaneOrigin_[0] + out.gazeGameUV[0] * cachedRightUnit_[0] * cachedWidthM_
                     - out.gazeGameUV[1] * cachedUpUnit_[0] * cachedHeightM_) - hitPt[0];
        float dpy = (cachedPlaneOrigin_[1] + out.gazeGameUV[0] * cachedRightUnit_[1] * cachedWidthM_
                     - out.gazeGameUV[1] * cachedUpUnit_[1] * cachedHeightM_) - hitPt[1];
        float dpz = (cachedPlaneOrigin_[2] + out.gazeGameUV[0] * cachedRightUnit_[2] * cachedWidthM_
                     - out.gazeGameUV[1] * cachedUpUnit_[2] * cachedHeightM_) - hitPt[2];
        if ((dpx * dpx + dpy * dpy + dpz * dpz) > (0.04f * 0.04f)) {  // > 4 cm plane shift (window dragged/resized!)
            basisValid_ = false;
        }
    }

    // 5. Gaze-local symmetric central-difference Jacobian around `out.gazeDir` (never `GetTransformForOverlayCoordinates`,
    //    which ignores SteamVR's DashboardScale / moved / undocked window transforms!).
    //    Central differences `p(+s) - p(-s)` cancel 2nd-order curvature bias (0.0% size ripple during eye motion)
    //    while measuring the exact local tangent on moved, tilted, or curved Theater panels!
    const double now = monoMs();
    if (!basisValid_ || (now - lastBasisSampleMs_) >= 40.0) {
        const float hmdRight[3] = {
            hmdPose.mDeviceToAbsoluteTracking.m[0][0],
            hmdPose.mDeviceToAbsoluteTracking.m[1][0],
            hmdPose.mDeviceToAbsoluteTracking.m[2][0],
        };
        const float hmdUp[3] = {
            hmdPose.mDeviceToAbsoluteTracking.m[0][1],
            hmdPose.mDeviceToAbsoluteTracking.m[1][1],
            hmdPose.mDeviceToAbsoluteTracking.m[2][1],
        };
        auto probeOffset = [&](float stepR, float stepU, float ptOut[3], float& uGameOut, float& vGameOut) -> bool {
            float dir[3] = {
                out.gazeDir[0] + stepR * hmdRight[0] + stepU * hmdUp[0],
                out.gazeDir[1] + stepR * hmdRight[1] + stepU * hmdUp[1],
                out.gazeDir[2] + stepR * hmdRight[2] + stepU * hmdUp[2],
            };
            if (!sfNormalize3(dir)) return false;
            ovr::VROverlayIntersectionParams_t p{
                {out.eyeOrigin[0], out.eyeOrigin[1], out.eyeOrigin[2]},
                {dir[0], dir[1], dir[2]},
                ovr::TrackingUniverseStanding,
            };
            ovr::VROverlayIntersectionResults_t r{};
            if (!fn.ComputeOverlayIntersection(ov, &p, &r) || r.fDistance <= 0.05f || r.fDistance >= 250.0f ||
                !std::isfinite(r.vUVs.v[0]) || !std::isfinite(r.vUVs.v[1])) {
                return false;
            }
            ptOut[0] = r.vPoint.v[0];
            ptOut[1] = r.vPoint.v[1];
            ptOut[2] = r.vPoint.v[2];
            sfOverlayUvToVulkanUv(r.vUVs.v[0], r.vUVs.v[1], uGameOut, vGameOut);
            return true;
        };

        const float kStepTan = 0.020f;  // ~1.15 deg symmetric offset around live gaze hit
        float pRp[3]{}, uRp = 0.0f, vRp = 0.0f;
        float pRm[3]{}, uRm = 0.0f, vRm = 0.0f;
        float pUp[3]{}, uUp = 0.0f, vUp = 0.0f;
        float pUm[3]{}, uUm = 0.0f, vUm = 0.0f;
        const bool okRp = probeOffset(+kStepTan, 0.0f, pRp, uRp, vRp);
        const bool okRm = probeOffset(-kStepTan, 0.0f, pRm, uRm, vRm);
        const bool okUp = probeOffset(0.0f, +kStepTan, pUp, uUp, vUp);
        const bool okUm = probeOffset(0.0f, -kStepTan, pUm, uUm, vUm);

        // Synthesize central-difference endpoints around `hitPt` when both +/- probes hit; fall back to one-sided near edges
        float h1[3]{}, u1 = 0.0f, v1 = 0.0f;
        float h2[3]{}, u2 = 0.0f, v2 = 0.0f;
        bool haveH1 = false, haveH2 = false;
        if (okRp && okRm) {
            for (int k = 0; k < 3; ++k) h1[k] = hitPt[k] + 0.5f * (pRp[k] - pRm[k]);
            u1 = out.gazeGameUV[0] + 0.5f * (uRp - uRm);
            v1 = out.gazeGameUV[1] + 0.5f * (vRp - vRm);
            haveH1 = true;
        } else if (okRp) {
            std::memcpy(h1, pRp, sizeof(h1)); u1 = uRp; v1 = vRp; haveH1 = true;
        } else if (okRm) {
            std::memcpy(h1, pRm, sizeof(h1)); u1 = uRm; v1 = vRm; haveH1 = true;
        }

        if (okUp && okUm) {
            for (int k = 0; k < 3; ++k) h2[k] = hitPt[k] + 0.5f * (pUp[k] - pUm[k]);
            u2 = out.gazeGameUV[0] + 0.5f * (uUp - uUm);
            v2 = out.gazeGameUV[1] + 0.5f * (vUp - vUm);
            haveH2 = true;
        } else if (okUp) {
            std::memcpy(h2, pUp, sizeof(h2)); u2 = uUp; v2 = vUp; haveH2 = true;
        } else if (okUm) {
            std::memcpy(h2, pUm, sizeof(h2)); u2 = uUm; v2 = vUm; haveH2 = true;
        }

        float jO[3] = {}, jU[3] = {}, jV[3] = {};
        if (haveH1 && haveH2 &&
            sfBuildJacobianScreenBasis(hitPt, out.gazeGameUV[0], out.gazeGameUV[1],
                                       h1, u1, v1, h2, u2, v2, jO, jU, jV)) {
            float wLen = std::sqrt(jU[0] * jU[0] + jU[1] * jU[1] + jU[2] * jU[2]);
            float hLen = std::sqrt(jV[0] * jV[0] + jV[1] * jV[1] + jV[2] * jV[2]);
            bool normalConsistent = true;
            if (hasHitNorm) {
                float jnx = jU[1] * jV[2] - jU[2] * jV[1];
                float jny = jU[2] * jV[0] - jU[0] * jV[2];
                float jnz = jU[0] * jV[1] - jU[1] * jV[0];
                float jn[3] = {jnx, jny, jnz};
                if (sfNormalize3(jn)) {
                    float align = std::fabs(jn[0] * hitNorm[0] + jn[1] * hitNorm[1] + jn[2] * hitNorm[2]);
                    if (align < 0.88f) normalConsistent = false;
                }
            }
            if (wLen > 0.05f && hLen > 0.05f && normalConsistent) {
                cachedRightUnit_[0] = jU[0] / wLen;
                cachedRightUnit_[1] = jU[1] / wLen;
                cachedRightUnit_[2] = jU[2] / wLen;
                cachedUpUnit_[0] = -jV[0] / hLen;
                cachedUpUnit_[1] = -jV[1] / hLen;
                cachedUpUnit_[2] = -jV[2] / hLen;

                float relW = std::fabs(wLen - cachedWidthM_) / std::max(cachedWidthM_, 0.05f);
                float relH = std::fabs(hLen - cachedHeightM_) / std::max(cachedHeightM_, 0.05f);
                if (!basisValid_ || std::max(relW, relH) > 0.025f) {
                    cachedWidthM_ = wLen;
                    cachedHeightM_ = hLen;
                }
                if (hasHitNorm) std::memcpy(cachedNormal_, hitNorm, sizeof(cachedNormal_));
                cachedTheaterHandle_ = ov;
                cachedTheaterKey_ = chosenKey;
                lastBasisSampleMs_ = now;
                basisValid_ = true;
            }
        }
    }

    // Never publish stale pre-move or uncalibrated default geometry!
    if (!basisValid_ || cachedWidthM_ <= 0.05f || cachedHeightM_ <= 0.05f) {
        out.mappingValid = false;
        return false;
    }

    if (!sfBuildAnchoredScreenBasis(
            hitPt, out.gazeGameUV[0], out.gazeGameUV[1],
            cachedRightUnit_, cachedWidthM_, cachedUpUnit_, cachedHeightM_,
            out.screenOrigin, out.screenAxisU, out.screenAxisV)) {
        out.mappingValid = false;
        return false;
    }
    std::memcpy(cachedPlaneOrigin_, out.screenOrigin, sizeof(cachedPlaneOrigin_));

    // 6. Canonicalize non-identity overlay texture bounds ONCE into game swapchain UV space [0..1],
    //    so both CPU `sfFlatVrsGenerateAngularMap` and GPU `flat_debug_ring.frag` consume identical UVs!
    out.contentRect[0] = 0.0f;
    out.contentRect[1] = 0.0f;
    out.contentRect[2] = 1.0f;
    out.contentRect[3] = 1.0f;
    if (fn.GetOverlayTextureBounds) {
        ovr::VRTextureBounds_t b{};
        if (fn.GetOverlayTextureBounds(ov, &b) == ovr::VROverlayError_None) {
            float u0 = std::min(b.uMin, b.uMax), u1 = std::max(b.uMin, b.uMax);
            float v0 = std::min(b.vMin, b.vMax), v1 = std::max(b.vMin, b.vMax);
            if (u1 - u0 > 0.05f && v1 - v0 > 0.05f &&
                (std::fabs(u0) > 1e-3f || std::fabs(v0) > 1e-3f ||
                 std::fabs(u1 - 1.0f) > 1e-3f || std::fabs(v1 - 1.0f) > 1e-3f)) {
                if (!sfMapSubrectScreenBasis(u0, v0, u1, v1,
                                             out.gazeGameUV[0], out.gazeGameUV[1],
                                             out.screenOrigin, out.screenAxisU, out.screenAxisV)) {
                    out.mappingValid = false;
                    return false;
                }
            }
        }
    }

    out.mappingValid = true;
    return true;
}

uint32_t OpenVrRuntime::activeSceneAppId() {
    if (!initialized_ || !fn.GetCurrentSceneProcessId || !fn.GetApplicationKeyByProcessId) return 0;
    uint32_t pid = fn.GetCurrentSceneProcessId();
    if (!pid) return 0;
    char key[ovr::k_unMaxApplicationKeyLength] = {};
    if (fn.GetApplicationKeyByProcessId(pid, key, sizeof(key)) != ovr::VRApplicationError_None) return 0;
    return appIdFromAppKey(key);
}

uint32_t OpenVrRuntime::activeScenePid() {
    if (!initialized_ || !fn.GetCurrentSceneProcessId) return 0;
    return fn.GetCurrentSceneProcessId();
}

bool OpenVrRuntime::launchApp(uint32_t appid, std::string& err) {
    if (!initialized_ || !fn.LaunchApplication) {
        err = "SteamVR not connected";
        return false;
    }
    std::string appKey = strfmt("steam.app.%u", appid);
    ovr::EVRApplicationError ae = fn.LaunchApplication(appKey.c_str());
    if (ae != ovr::VRApplicationError_None) {
        err = strfmt("IVRApplications::LaunchApplication(%s) error=%d", appKey.c_str(), static_cast<int>(ae));
        return false;
    }
    return true;
}

void OpenVrRuntime::hideDashboardOverlay() {
    if (initialized_ && mainOverlay_ && fn.HideOverlay) {
        fn.HideOverlay(mainOverlay_);
    }
}

bool OpenVrRuntime::sampleCompositor(CompositorSample& out) {
    if (!initialized_ || !fn.GetCumulativeStats) return false;
    ovr::Compositor_CumulativeStats st{};
    fn.GetCumulativeStats(&st, sizeof(st));
    out.valid = true;
    out.pid = st.m_nPid;
    out.presents = st.m_nNumFramePresents;
    out.dropped = st.m_nNumDroppedFrames;
    out.reprojected = st.m_nNumReprojectedFrames;
    out.submits = st.m_nNumFrameSubmits;
    out.gpuMs = 0.0f;
    if (fn.GetFrameTiming) {
        ovr::Compositor_FrameTiming ft{};
        ft.m_nSize = sizeof(ft);
        if (fn.GetFrameTiming(&ft, 0)) out.gpuMs = ft.m_flTotalRenderGpuMs;
    }
    return true;
}

float OpenVrRuntime::displayHz() {
    if (!initialized_ || !fn.GetFloatTrackedDeviceProperty) return 0.0f;
    ovr::ETrackedPropertyError e = ovr::TrackedProp_Success;
    float hz = fn.GetFloatTrackedDeviceProperty(ovr::k_unTrackedDeviceIndex_Hmd, ovr::Prop_DisplayFrequency_Float, &e);
    return e == ovr::TrackedProp_Success ? hz : 0.0f;
}

std::vector<std::string> OpenVrRuntime::vulkanInstanceExtensions() {
    std::vector<std::string> out;
    if (!fn.GetVulkanInstanceExtensionsRequired) return out;
    uint32_t n = fn.GetVulkanInstanceExtensionsRequired(nullptr, 0);
    if (!n) return out;
    std::string buf(n, '\0');
    fn.GetVulkanInstanceExtensionsRequired(&buf[0], n);
    for (const std::string& s : split(buf.c_str(), ' '))
        if (!s.empty()) out.push_back(s);
    return out;
}

std::vector<std::string> OpenVrRuntime::vulkanDeviceExtensions(VkPhysicalDevice phys) {
    std::vector<std::string> out;
    if (!fn.GetVulkanDeviceExtensionsRequired) return out;
    auto* p = reinterpret_cast<ovr::VkPhysicalDevice_T*>(phys);
    uint32_t n = fn.GetVulkanDeviceExtensionsRequired(p, nullptr, 0);
    if (!n) return out;
    std::string buf(n, '\0');
    fn.GetVulkanDeviceExtensionsRequired(p, &buf[0], n);
    for (const std::string& s : split(buf.c_str(), ' '))
        if (!s.empty()) out.push_back(s);
    return out;
}

VkPhysicalDevice OpenVrRuntime::outputDevice(VkInstance instance) {
    if (!fn.GetOutputDevice) return VK_NULL_HANDLE;
    uint64_t dev = 0;
    fn.GetOutputDevice(&dev, ovr::TextureType_Vulkan, reinterpret_cast<ovr::VkInstance_T*>(instance));
    return reinterpret_cast<VkPhysicalDevice>(static_cast<uintptr_t>(dev));
}

std::string OpenVrRuntime::overlayErrorName(ovr::EVROverlayError e) {
    if (fn.GetOverlayErrorNameFromEnum) {
        if (const char* n = fn.GetOverlayErrorNameFromEnum(e)) return n;
    }
    return strfmt("EVROverlayError=%d", static_cast<int>(e));
}

// ---------------------------------------------------------------------------------------------

int findProcessByComm(const std::string& comm) {
    for (const std::string& name : listDir("/proc")) {
        long pid = 0;
        if (!parseInt(name, pid)) continue;
        std::string c;
        if (readFile("/proc/" + name + "/comm", c, 256) && trim(c) == comm) return static_cast<int>(pid);
    }
    return -1;
}

std::map<std::string, std::string> readProcEnviron(int pid) {
    std::map<std::string, std::string> env;
    std::string raw;
    if (!readFile(strfmt("/proc/%d/environ", pid), raw, 1u << 20)) return env;
    size_t start = 0;
    while (start < raw.size()) {
        size_t end = raw.find('\0', start);
        if (end == std::string::npos) end = raw.size();
        std::string kv = raw.substr(start, end - start);
        size_t eq = kv.find('=');
        if (eq != std::string::npos) env[kv.substr(0, eq)] = kv.substr(eq + 1);
        start = end + 1;
    }
    return env;
}

bool importCompositorEnvironment(bool* ldChanged) {
    if (ldChanged) *ldChanged = false;
    int pid = findProcessByComm("vrcompositor");
    if (pid < 0) return false;
    std::map<std::string, std::string> env = readProcEnviron(pid);
    for (const char* key : kImportedEnvKeys) {
        auto it = env.find(key);
        if (it == env.end()) continue;
        const char* cur = getenv(key);
        if (ldChanged && std::strcmp(key, "LD_LIBRARY_PATH") == 0 && (!cur || it->second != cur)) *ldChanged = true;
        setenv(key, it->second.c_str(), 1);
    }
    return true;
}

std::string verifyAbiAgainstJson(const std::string& jsonPath, bool& ok) {
    ok = true;
    std::string text;
    Json api;
    if (!readFile(jsonPath, text, 32u << 20) || !Json::parse(text, api)) {
        ok = false;
        return "cannot read/parse " + jsonPath + "\n";
    }
    std::map<std::string, std::string> consts;
    const Json& cs = api.get("consts");
    for (size_t i = 0; i < cs.size(); ++i) consts[cs.at(i).get("constname").asString()] = cs.at(i).get("constval").asString();
    struct Iface {
        const char* name;
        const char* pinned;
        const char* const* methods;
        size_t count;
    };
    const Iface ifaces[] = {
        {"IVROverlay", ovr::kIVROverlayVersion, ovr::kIVROverlayMethods, std::size(ovr::kIVROverlayMethods)},
        {"IVRApplications", ovr::kIVRApplicationsVersion, ovr::kIVRApplicationsMethods, std::size(ovr::kIVRApplicationsMethods)},
        {"IVRSettings", ovr::kIVRSettingsVersion, ovr::kIVRSettingsMethods, std::size(ovr::kIVRSettingsMethods)},
        {"IVRCompositor", ovr::kIVRCompositorVersion, ovr::kIVRCompositorMethods, std::size(ovr::kIVRCompositorMethods)},
        {"IVRSystem", ovr::kIVRSystemVersion, ovr::kIVRSystemMethods, std::size(ovr::kIVRSystemMethods)},
    };
    std::string report;
    for (const Iface& ifc : ifaces) {
        std::string deviceVer = consts[std::string(ifc.name) + "_Version"];
        std::vector<std::string> names;
        const Json& ms = api.get("methods");
        for (size_t i = 0; i < ms.size(); ++i)
            if (ms.at(i).get("classname").asString() == std::string("vr::") + ifc.name)
                names.push_back(ms.at(i).get("methodname").asString());
        if (deviceVer != ifc.pinned) {
            report += strfmt("%-16s runtime SDK %s, HUD requests %s (backward-compatible FnTable)\n", ifc.name,
                             deviceVer.empty() ? "?" : deviceVer.c_str(), ifc.pinned);
            continue;
        }
        bool same = names.size() == ifc.count;
        for (size_t i = 0; same && i < names.size(); ++i) same = names[i] == ifc.methods[i];
        if (!same) ok = false;
        report += strfmt("%-16s %s %s (%zu methods)\n", ifc.name, ifc.pinned, same ? "OK" : "MISMATCH", names.size());
    }
    return report;
}

std::string buildVrManifest(const std::string& binaryPath, const std::string& iconPath) {
    Json en = Json::object();
    en.set("name", Json::string("Steam Frame Upscaler"));
    en.set("description", Json::string("Native OpenXR super-resolution tuning & live telemetry flyout"));
    Json strings = Json::object();
    strings.set("en_us", en);
    Json app = Json::object();
    app.set("app_key", Json::string(kAppKey));
    app.set("launch_type", Json::string("binary"));
    app.set("binary_path_linux", Json::string(binaryPath));
    app.set("binary_path_linux_arm", Json::string(binaryPath));  // key vrserver reads on linuxarm64 (Steam Frame)
    app.set("arguments", Json::string(""));
    app.set("image_path", Json::string(iconPath));
    app.set("is_dashboard_overlay", Json::boolean(true));
    app.set("strings", strings);
    Json apps = Json::array();
    apps.push(app);
    Json root = Json::object();
    root.set("source", Json::string("builtin"));
    root.set("applications", apps);
    return root.dump(2) + "\n";
}

}  // namespace sfhud
