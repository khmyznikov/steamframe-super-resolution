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
    eyeCalibCached_ = false;
    cachedTheaterHandle_ = 0;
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

bool OpenVrRuntime::sampleTheaterOverlay(uint32_t appid, TheaterOverlaySample& out) {
    out = TheaterOverlaySample{};
    if (!initialized_ || !fn.FindOverlay || !fn.IsOverlayVisible || !fn.ComputeOverlayIntersection ||
        !fn.GetProjectionMatrix || !fn.GetEyeToHeadTransform || !fn.GetDeviceToAbsoluteTrackingPose) {
        return false;
    }

    // 1. Discover visible Gamescope desktop-game theater overlay (never Steam dashboard UI!)
    ovr::VROverlayHandle_t ov = 0;
    std::string chosenKey;
    std::string appKey = strfmt("valve.steam.desktopgame.%u", appid);
    const char* fallbacks[] = {
        appKey.c_str(),
        "valve.steam.desktopgame.0",
        "valve.steam.desktopgame.1",
        "valve.steam.desktopgame.2",
        "valve.steam.desktopgame.3",
        "valve.steam.desktopgame",
    };
    for (const char* k : fallbacks) {
        ovr::VROverlayHandle_t h = 0;
        if (fn.FindOverlay(k, &h) == ovr::VROverlayError_None && h != 0 && fn.IsOverlayVisible(h)) {
            ov = h;
            chosenKey = k;
            break;
        }
    }
    if (ov == 0) {
        cachedTheaterHandle_ = 0;
        return false;
    }
    out.overlayVisible = true;
    out.overlayAppId = appid;
    out.overlayKey = chosenKey;

    // 2. Cache static eye projection & eye-to-head transforms once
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

    // 3. Query HMD standing pose (+18 ms lookahead for Gamescope swapchain queue) + live eye gaze NDC
    ovr::TrackedDevicePose_t hmdPose{};
    fn.GetDeviceToAbsoluteTrackingPose(ovr::TrackingUniverseStanding, 0.018f, &hmdPose, 1);
    if (!hmdPose.bPoseIsValid || !sfIsRigidMat34(hmdPose.mDeviceToAbsoluteTracking.m)) {
        return false;
    }
    out.poseValid = true;

    float ndc[2][2] = {};
    if (!sampleEyeGaze(ndc[0], ndc[1])) {
        return false;
    }
    out.gazeValid = true;

    // 4. Intersect both eye rays with the Gamescope theater overlay (vergence-accurate)
    float hitPtSum[3] = {0.0f, 0.0f, 0.0f};
    float eyeOrigSum[3] = {0.0f, 0.0f, 0.0f};
    float uvSum[2] = {0.0f, 0.0f};
    int hits = 0;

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
        if (fn.ComputeOverlayIntersection(ov, &params, &res) && res.fDistance > 0.05f && res.fDistance < 250.0f) {
            hitPtSum[0] += res.vPoint.v[0];
            hitPtSum[1] += res.vPoint.v[1];
            hitPtSum[2] += res.vPoint.v[2];
            eyeOrigSum[0] += wOrig[0];
            eyeOrigSum[1] += wOrig[1];
            eyeOrigSum[2] += wOrig[2];
            uvSum[0] += res.vUVs.v[0];
            uvSum[1] += res.vUVs.v[1];
            ++hits;
        }
    }
    if (hits == 0) {
        return false;
    }

    float invHits = 1.0f / static_cast<float>(hits);
    float hitPt[3] = {hitPtSum[0] * invHits, hitPtSum[1] * invHits, hitPtSum[2] * invHits};
    out.eyeOrigin[0] = eyeOrigSum[0] * invHits;
    out.eyeOrigin[1] = eyeOrigSum[1] * invHits;
    out.eyeOrigin[2] = eyeOrigSum[2] * invHits;
    out.gazeDir[0] = hitPt[0] - out.eyeOrigin[0];
    out.gazeDir[1] = hitPt[1] - out.eyeOrigin[1];
    out.gazeDir[2] = hitPt[2] - out.eyeOrigin[2];
    if (!sfNormalize3(out.gazeDir)) {
        return false;
    }

    float uOv = uvSum[0] * invHits;
    float vOv = uvSum[1] * invHits;
    sfOverlayUvToVulkanUv(uOv, vOv, out.gazeGameUV[0], out.gazeGameUV[1]);

    if (fn.GetOverlayTextureBounds) {
        ovr::VRTextureBounds_t b{};
        if (fn.GetOverlayTextureBounds(ov, &b) == ovr::VROverlayError_None) {
            float u0 = std::min(b.uMin, b.uMax), u1 = std::max(b.uMin, b.uMax);
            float v0 = std::min(b.vMin, b.vMax), v1 = std::max(b.vMin, b.vMax);
            if (u1 - u0 > 0.05f && v1 - v0 > 0.05f) {
                out.contentRect[0] = u0;
                out.contentRect[1] = v0;
                out.contentRect[2] = u1;
                out.contentRect[3] = v1;
            }
        }
    }

    // 5. Measure TRUE world-space screen tangent basis directly via 2x2 finite-difference Jacobian
    //    of ComputeOverlayIntersection! Unlike GetOverlayWidthInMeters / GetTransformForOverlayCoordinates
    //    (which ignore SteamVR's DashboardScale / Theater window resize), ComputeOverlayIntersection
    //    reflects the exact scaled world geometry, distance, tilt, and local curvature in real time.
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
    auto probeHit = [&](float stepR, float stepU, float ptOut[3], float& uGameOut, float& vGameOut) -> bool {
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
        if (!fn.ComputeOverlayIntersection(ov, &p, &r) || r.fDistance <= 0.05f || r.fDistance >= 250.0f) {
            return false;
        }
        ptOut[0] = r.vPoint.v[0];
        ptOut[1] = r.vPoint.v[1];
        ptOut[2] = r.vPoint.v[2];
        sfOverlayUvToVulkanUv(r.vUVs.v[0], r.vUVs.v[1], uGameOut, vGameOut);
        return true;
    };

    // Step ~1.0 deg inward toward UV center (0.5, 0.5) so probes stay inside the window even near borders
    const float kStepTan = 0.017455f;
    const float signR = (out.gazeGameUV[0] > 0.5f) ? -1.0f : 1.0f;
    const float signU = (out.gazeGameUV[1] < 0.5f) ? -1.0f : 1.0f;  // vGame=0 is top, so step -up when vGame < 0.5
    float pt1[3] = {}, u1 = 0.0f, v1 = 0.0f;
    float pt2[3] = {}, u2 = 0.0f, v2 = 0.0f;
    bool gotH = probeHit(signR * kStepTan, 0.0f, pt1, u1, v1) ||
                probeHit(-signR * kStepTan, 0.0f, pt1, u1, v1) ||
                probeHit(signR * 0.0045f, 0.0f, pt1, u1, v1);
    bool gotV = probeHit(0.0f, signU * kStepTan, pt2, u2, v2) ||
                probeHit(0.0f, -signU * kStepTan, pt2, u2, v2) ||
                probeHit(0.0f, signU * 0.0045f, pt2, u2, v2);

    if (gotH && gotV &&
        sfBuildJacobianScreenBasis(hitPt, out.gazeGameUV[0], out.gazeGameUV[1],
                                   pt1, u1, v1, pt2, u2, v2,
                                   out.screenOrigin, out.screenAxisU, out.screenAxisV)) {
        float wLen = std::sqrt(out.screenAxisU[0] * out.screenAxisU[0] +
                               out.screenAxisU[1] * out.screenAxisU[1] +
                               out.screenAxisU[2] * out.screenAxisU[2]);
        float hLen = std::sqrt(out.screenAxisV[0] * out.screenAxisV[0] +
                               out.screenAxisV[1] * out.screenAxisV[1] +
                               out.screenAxisV[2] * out.screenAxisV[2]);
        if (wLen > 0.05f && hLen > 0.05f) {
            cachedRightUnit_[0] = out.screenAxisU[0] / wLen;
            cachedRightUnit_[1] = out.screenAxisU[1] / wLen;
            cachedRightUnit_[2] = out.screenAxisU[2] / wLen;
            cachedUpUnit_[0] = -out.screenAxisV[0] / hLen;
            cachedUpUnit_[1] = -out.screenAxisV[1] / hLen;
            cachedUpUnit_[2] = -out.screenAxisV[2] / hLen;
            cachedWidthM_ = wLen;
            cachedHeightM_ = hLen;
            cachedTheaterHandle_ = ov;
            cachedTheaterKey_ = chosenKey;
        }
        out.mappingValid = true;
        return true;
    }

    // Fallback to cached Jacobian basis or GetTransformForOverlayCoordinates if a border probe missed
    double now = monoMs();
    if (ov != cachedTheaterHandle_ || chosenKey != cachedTheaterKey_ || (now - lastBasisSampleMs_) >= 250.0) {
        cachedTheaterHandle_ = ov;
        cachedTheaterKey_ = chosenKey;
        lastBasisSampleMs_ = now;
        if (fn.GetTransformForOverlayCoordinates) {
            ovr::HmdVector2_t ms{1.0f, 1.0f};
            if (fn.GetOverlayMouseScale) {
                fn.GetOverlayMouseScale(ov, &ms);
                if (ms.v[0] <= 0.0f) ms.v[0] = 1.0f;
                if (ms.v[1] <= 0.0f) ms.v[1] = 1.0f;
            }
            ovr::HmdMatrix34_t xL{}, xR{}, xB{}, xT{};
            if (fn.GetTransformForOverlayCoordinates(ov, ovr::TrackingUniverseStanding, {0.25f * ms.v[0], 0.50f * ms.v[1]}, &xL) == ovr::VROverlayError_None &&
                fn.GetTransformForOverlayCoordinates(ov, ovr::TrackingUniverseStanding, {0.75f * ms.v[0], 0.50f * ms.v[1]}, &xR) == ovr::VROverlayError_None &&
                fn.GetTransformForOverlayCoordinates(ov, ovr::TrackingUniverseStanding, {0.50f * ms.v[0], 0.25f * ms.v[1]}, &xB) == ovr::VROverlayError_None &&
                fn.GetTransformForOverlayCoordinates(ov, ovr::TrackingUniverseStanding, {0.50f * ms.v[0], 0.75f * ms.v[1]}, &xT) == ovr::VROverlayError_None) {
                float rx = (xR.m[0][3] - xL.m[0][3]) * 2.0f;
                float ry = (xR.m[1][3] - xL.m[1][3]) * 2.0f;
                float rz = (xR.m[2][3] - xL.m[2][3]) * 2.0f;
                float ux = (xT.m[0][3] - xB.m[0][3]) * 2.0f;
                float uy = (xT.m[1][3] - xB.m[1][3]) * 2.0f;
                float uz = (xT.m[2][3] - xB.m[2][3]) * 2.0f;
                float wLen = std::sqrt(rx * rx + ry * ry + rz * rz);
                float hLen = std::sqrt(ux * ux + uy * uy + uz * uz);
                if (wLen > 0.1f && hLen > 0.1f) {
                    cachedRightUnit_[0] = rx / wLen;
                    cachedRightUnit_[1] = ry / wLen;
                    cachedRightUnit_[2] = rz / wLen;
                    cachedUpUnit_[0] = ux / hLen;
                    cachedUpUnit_[1] = uy / hLen;
                    cachedUpUnit_[2] = uz / hLen;
                    cachedWidthM_ = wLen;
                    cachedHeightM_ = hLen;
                }
            }
        }
    }

    out.mappingValid = sfBuildAnchoredScreenBasis(
        hitPt, out.gazeGameUV[0], out.gazeGameUV[1],
        cachedRightUnit_, cachedWidthM_, cachedUpUnit_, cachedHeightM_,
        out.screenOrigin, out.screenAxisU, out.screenAxisV);
    return out.mappingValid;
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
