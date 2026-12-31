#include "vr_runtime.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <iterator>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "json.h"
#include "util.h"

namespace sfhud {

namespace {
uint64_t rtMonoNs() {
    struct timespec ts = {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

uint64_t rtMonoRawNs() {
    struct timespec ts = {};
#ifdef CLOCK_MONOTONIC_RAW
    if (clock_gettime(CLOCK_MONOTONIC_RAW, &ts) == 0) {
        return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
    }
#endif
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

const char* eyeServerMmapPath() {
    const char* env = std::getenv("SF_VR_EYE_SERVER_MMAP");
    return (env && env[0] != '\0') ? env : "/dev/shm/eye-server.mmap";
}

float computeArrayMedian(const float* src, uint32_t count) {
    if (count == 0u) return 0.0f;
    float tmp[EyeTrackingLogState::kCleanCap]{};
    const uint32_t n = std::min(count, EyeTrackingLogState::kCleanCap);
    for (uint32_t i = 0u; i < n; ++i) tmp[i] = src[i];
    std::sort(tmp, tmp + n);
    if ((n & 1u) != 0u) return tmp[n / 2u];
    return 0.5f * (tmp[n / 2u - 1u] + tmp[n / 2u]);
}

bool parseMaxClickCorrectedDeg(const std::string& line, float& outMaxCorrDeg) {
    outMaxCorrDeg = 0.0f;
    bool foundAny = false;
    size_t pos = 0u;
    while ((pos = line.find("corrected ", pos)) != std::string::npos) {
        pos += 10u;
        float cVal = 0.0f;
        if (std::sscanf(line.c_str() + pos, "%f", &cVal) == 1 && std::isfinite(cVal)) {
            outMaxCorrDeg = std::max(outMaxCorrDeg, std::fabs(cVal));
            foundAny = true;
        }
    }
    return foundAny;
}
}  // namespace

void EyeTrackingLogState::admitCleanSolve(const SfValveStereoUsercal& solved) {
    const auto& eL = solved.eye[0];
    const auto& eR = solved.eye[1];
    cleanEyeRing[0][cleanHead] = eL;
    cleanEyeRing[1][cleanHead] = eR;
    cleanAlphaRad[cleanHead]   = -0.5f * (eL.rotDeg[1] + eR.rotDeg[1]) * kSfDeg2Rad;
    cleanBetaRad[cleanHead]    = +0.5f * (eL.rotDeg[0] + eR.rotDeg[0]) * kSfDeg2Rad;
    cleanHead = (cleanHead + 1u) % kCleanCap;
    if (cleanCount < kCleanCap) ++cleanCount;

    medianAlphaRad = computeArrayMedian(cleanAlphaRad, cleanCount);
    medianBetaRad  = computeArrayMedian(cleanBetaRad, cleanCount);
    hasCleanMedian = true;

    SfValveEyeUsercal nextEye[2]{};
    for (int e = 0; e < 2; ++e) {
        float rx[kCleanCap]{}, ry[kCleanCap]{}, rz[kCleanCap]{}, gk[kCleanCap]{};
        for (uint32_t i = 0u; i < cleanCount; ++i) {
            rx[i] = cleanEyeRing[e][i].rotDeg[0];
            ry[i] = cleanEyeRing[e][i].rotDeg[1];
            rz[i] = cleanEyeRing[e][i].rotDeg[2];
            gk[i] = cleanEyeRing[e][i].k;
        }
        nextEye[e].rotDeg[0] = computeArrayMedian(rx, cleanCount);
        nextEye[e].rotDeg[1] = computeArrayMedian(ry, cleanCount);
        nextEye[e].rotDeg[2] = computeArrayMedian(rz, cleanCount);
        nextEye[e].k         = computeArrayMedian(gk, cleanCount);
    }

    const float disp = std::max(
        sfEyeUsercalPointingStepDeg(nextEye[0], cleanBaseline.eye[0]),
        sfEyeUsercalPointingStepDeg(nextEye[1], cleanBaseline.eye[1]));
    if (!hasCleanBaseline || disp > 0.02f ||
        std::fabs(nextEye[0].rotDeg[2] - cleanBaseline.eye[0].rotDeg[2]) > 0.10f ||
        std::fabs(nextEye[1].rotDeg[2] - cleanBaseline.eye[1].rotDeg[2]) > 0.10f) {
        ++baselineGen;
    }
    cleanBaseline.eye[0]      = nextEye[0];
    cleanBaseline.eye[1]      = nextEye[1];
    cleanBaseline.clickRmsDeg = solved.clickRmsDeg;
    cleanBaseline.solveCount  = solved.solveCount;
    hasCleanBaseline          = true;
}

void EyeTrackingLogState::ingestLine(const std::string& line) {
    // 1. Daemon startup banner: Usercal starts at exact identity `((0,0,0), k=1.0)`; clear prior-session history!
    size_t spPos = line.find("startup with PID=");
    if (spPos != std::string::npos) {
        int parsedPid = -1;
        if (std::sscanf(line.c_str() + spPos, "startup with PID=%d", &parsedPid) == 1 && parsedPid > 0) {
            logPid = parsedPid;
        }
        hasStartupBanner      = true;
        hmdOffSeen            = false;
        pendingPhysicalRewear = false;
        pendingBadClick       = false;
        awaitingTerms         = false;
        solveHoldFrames       = 0u;
        lastLiveStepDeg       = 0.0f;
        live                  = SfValveStereoUsercal{};
        prevLive              = SfValveStereoUsercal{};
        resetCleanState();
        return;
    }

    // 2. Physical HMD off -> HMD on transitions:
    //    Start a fresh per-wear sample ring (so prior-wear solves never dilute the new strap sit),
    //    retaining `cleanBaseline` only as a provisional fallback until the new wear solves cleanly.
    if (line.find("HMD off, stopping eye tracking") != std::string::npos) {
        hmdOffSeen      = true;
        awaitingTerms   = false;
        pendingBadClick = false;
        return;
    }
    if (line.find("HMD on, starting eye tracking") != std::string::npos) {
        if (hmdOffSeen) {
            pendingPhysicalRewear = true;
            hmdOffSeen            = false;
            cleanCount            = 0u;
            cleanHead             = 0u;
            recoveryStreak        = 0u;
        }
        awaitingTerms   = false;
        pendingBadClick = false;
        return;
    }

    // 2b. Detect off-gaze laser clicks (`Usercal click accepted: L used (raw ..., corrected ...)`):
    //     Any click with >4.5 deg corrected residual quarantines immediate trust and resets recovery corroboration!
    if (line.find("Usercal click accepted:") != std::string::npos) {
        float maxCorrDeg = 0.0f;
        if (parseMaxClickCorrectedDeg(line, maxCorrDeg) && maxCorrDeg > 4.5f) {
            pendingBadClick = true;
            recoveryStreak  = 0u;
        }
        return;
    }

    // 3. Synchronous `Usercal solve (... ms): L rot (rx ry rz) deg k kL, R rot (rx ry rz) deg k kR`
    if (line.find("Usercal solve") != std::string::npos) {
        size_t pos = line.find("): L rot (");
        if (pos != std::string::npos) {
            float lx = 0.0f, ly = 0.0f, lz = 0.0f, lk = 1.0f;
            float rx = 0.0f, ry = 0.0f, rz = 0.0f, rk = 1.0f;
            if (std::sscanf(line.c_str() + pos, "): L rot (%f %f %f) deg k %f, R rot (%f %f %f) deg k %f",
                            &lx, &ly, &lz, &lk, &rx, &ry, &rz, &rk) == 8 &&
                std::isfinite(lx) && std::isfinite(ly) && std::isfinite(lz) && std::isfinite(lk) &&
                std::isfinite(rx) && std::isfinite(ry) && std::isfinite(rz) && std::isfinite(rk)) {
                prevLive = live;
                const float dL = std::hypot(lx - prevLive.eye[0].rotDeg[0], ly - prevLive.eye[0].rotDeg[1]);
                const float dR = std::hypot(rx - prevLive.eye[1].rotDeg[0], ry - prevLive.eye[1].rotDeg[1]);
                live.eye[0].rotDeg[0] = lx; live.eye[0].rotDeg[1] = ly; live.eye[0].rotDeg[2] = lz; live.eye[0].k = lk;
                live.eye[1].rotDeg[0] = rx; live.eye[1].rotDeg[1] = ry; live.eye[1].rotDeg[2] = rz; live.eye[1].k = rk;
                const float rayStep = std::max(
                    sfEyeUsercalPointingStepDeg(live.eye[0], prevLive.eye[0]),
                    sfEyeUsercalPointingStepDeg(live.eye[1], prevLive.eye[1]));
                lastLiveStepDeg = std::max(std::max(dL, dR), rayStep);
                if (lastLiveStepDeg > 1.0f) {
                    // Hold output across 2 sensor exposures (~10-67 ms) so async solver->camera thread handoff never twitches
                    solveHoldFrames = 2u;
                }
                ++live.solveCount;
                awaitingTerms = true;
                return;
            }
        }
    }

    // 4. Paired `Usercal terms: click n <nc> rms <c_rms>, stereo n <ns> rms <s_rms>, overlay n <no> (<trm> trimmed) rms <o_rms>, vor n <nv> rms <v_rms>`
    if (awaitingTerms) {
        size_t tpos = line.find("Usercal terms: click n ");
        if (tpos != std::string::npos) {
            awaitingTerms = false;
            int clickN = 0, stereoN = 0, overlayN = 0, trimmedN = 0, vorN = 0;
            float clickRms = 99.0f, stereoRms = 99.0f, overlayRms = 99.0f, vorRms = 99.0f;
            int nRead = std::sscanf(
                line.c_str() + tpos,
                "Usercal terms: click n %d rms %f, stereo n %d rms %f, overlay n %d (%d trimmed) rms %f, vor n %d rms %f",
                &clickN, &clickRms, &stereoN, &stereoRms, &overlayN, &trimmedN, &overlayRms, &vorN, &vorRms);
            if (nRead >= 4 && std::isfinite(clickRms) && std::isfinite(stereoRms)) {
                live.clickRmsDeg = clickRms;
                const auto& eL = live.eye[0];
                const auto& eR = live.eye[1];
                const bool saneFit =
                    (eL.rotDeg[0] >= -14.0f && eL.rotDeg[0] <= 10.0f &&
                     eR.rotDeg[0] >= -14.0f && eR.rotDeg[0] <= 10.0f &&
                     std::fabs(eL.rotDeg[1]) <= 7.5f && std::fabs(eR.rotDeg[1]) <= 7.5f &&
                     std::fabs(eL.rotDeg[2]) <= 14.0f && std::fabs(eR.rotDeg[2]) <= 14.0f &&
                     std::fabs(eL.rotDeg[0] - eR.rotDeg[0]) <= 6.0f &&
                     std::fabs(eL.rotDeg[1] - eR.rotDeg[1]) <= 6.0f &&
                     eL.k >= 0.85f && eL.k <= 1.22f && eR.k >= 0.85f && eR.k <= 1.22f);

                const bool cleanClickOrClickFree =
                    !pendingBadClick &&
                    (((clickN == 0 && nRead >= 9 && (vorN >= 6 || overlayN >= 16)) ||
                      (clickN >= 1 && clickRms <= 4.0f)) &&
                     (stereoRms <= 2.8f));

                if (saneFit && cleanClickOrClickFree) {
                    recoveryStreak = 0u;
                    admitCleanSolve(live);
                } else {
                    // Corroborated passive recovery when historical outlier clicks remain in Valve's 7-slot click ring
                    // during gamepad/click-free play, while Huber-trimmed VOR + Overlay + Stereo have converged:
                    const bool passiveSupported =
                        saneFit && !pendingBadClick &&
                        std::fabs(eL.rotDeg[1]) <= 6.0f && std::fabs(eR.rotDeg[1]) <= 6.0f &&
                        nRead >= 9 &&
                        vorN >= 32 && vorRms <= 1.50f &&
                        overlayN >= 48 && trimmedN <= 1 && overlayRms <= 1.90f &&
                        stereoN >= 100 && stereoRms <= 2.50f &&
                        (live.solveCount <= 1u || lastLiveStepDeg <= 1.85f);
                    if (passiveSupported) {
                        if (recoveryStreak == 0u) {
                            prevRecoveryCand = live;
                            recoveryBuf[0]   = live;
                            recoveryStreak   = 1u;
                        } else {
                            const float candDisp = std::max(
                                sfEyeUsercalPointingStepDeg(eL, prevRecoveryCand.eye[0]),
                                sfEyeUsercalPointingStepDeg(eR, prevRecoveryCand.eye[1]));
                            prevRecoveryCand = live;
                            if (candDisp <= 1.80f) {
                                if (recoveryStreak < 3u) {
                                    recoveryBuf[recoveryStreak] = live;
                                }
                                ++recoveryStreak;
                                if (recoveryStreak == 3u) {
                                    // Atomically rebase clean ring onto the 3 mutually corroborated solves if fit shifted >2 deg
                                    if (hasCleanBaseline) {
                                        const float shiftDeg = std::max(
                                            sfEyeUsercalPointingStepDeg(eL, cleanBaseline.eye[0]),
                                            sfEyeUsercalPointingStepDeg(eR, cleanBaseline.eye[1]));
                                        if (shiftDeg > 2.0f) {
                                            cleanCount = 0u;
                                            cleanHead  = 0u;
                                        }
                                    }
                                    admitCleanSolve(recoveryBuf[0]);
                                    admitCleanSolve(recoveryBuf[1]);
                                    admitCleanSolve(recoveryBuf[2]);
                                } else if (recoveryStreak > 3u) {
                                    admitCleanSolve(live);
                                }
                            } else {
                                recoveryBuf[0] = live;
                                recoveryStreak = 1u;
                            }
                        }
                    } else {
                        recoveryStreak = 0u;
                    }
                }
                pendingBadClick = false;
            }
        }
    }
}

void EyeTrackingLogState::ingestText(const std::string& chunk) {
    size_t start = 0;
    while (start < chunk.size()) {
        size_t nl = chunk.find('\n', start);
        if (nl == std::string::npos) {
            ingestLine(chunk.substr(start));
            break;
        }
        size_t len = nl - start;
        if (len > 0 && chunk[start + len - 1] == '\r') --len;
        ingestLine(chunk.substr(start, len));
        start = nl + 1;
    }
}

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
    SLOT(overlay, kIVROverlayMethods, IsDashboardVisible);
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
    closeEyeServerMmap();
    poseRing_.clear();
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

void OpenVrRuntime::closeEyeServerMmap() {
    if (eyeServerPtr_ && eyeServerLen_ > 0) {
        munmap(const_cast<void*>(eyeServerPtr_), eyeServerLen_);
    }
    eyeServerPtr_ = nullptr;
    eyeServerLen_ = 0;
    eyeServerIno_ = 0;
}

bool OpenVrRuntime::ensureEyeServerMmap(uint64_t nowMonoNs) {
    const char* path = eyeServerMmapPath();
    if (eyeServerPtr_) {
        // Re-check inode every ~2 s only while eye samples are inactive so we recover if `eyetracking` restarts
        if (lastFreshEyeSampleNs_ != 0ULL && nowMonoNs > lastFreshEyeSampleNs_ &&
            (nowMonoNs - lastFreshEyeSampleNs_) > 2000000000ULL &&
            (nowMonoNs - lastEyeMmapProbeNs_) > 2000000000ULL) {
            lastEyeMmapProbeNs_ = nowMonoNs;
            struct stat st = {};
            if (::stat(path, &st) == 0 && static_cast<uint64_t>(st.st_ino) != eyeServerIno_) {
                closeEyeServerMmap();
                eyeLogIno_ = 0;
                eyeLogState_.resetForNewFile();
                lastAppliedBaselineGen_ = 0;
                passiveEyeCalib_.resetAll();
            } else if (::stat(path, &st) != 0) {
                closeEyeServerMmap();
            }
        }
        if (eyeServerPtr_) return true;
    }

    if (lastEyeMmapProbeNs_ != 0ULL && nowMonoNs >= lastEyeMmapProbeNs_ &&
        (nowMonoNs - lastEyeMmapProbeNs_) < 500000000ULL) {
        return false;
    }
    lastEyeMmapProbeNs_ = nowMonoNs;

    // Strictly PROT_READ | MAP_SHARED: NEVER participate in `eyetracking`'s pthread_mutex!
    int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st = {};
    if (::fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(kSfEyeServerMinMmapBytes)) {
        ::close(fd);
        return false;
    }
    size_t mapLen = static_cast<size_t>(st.st_size);
    void* mp = ::mmap(nullptr, mapLen, PROT_READ, MAP_SHARED, fd, 0);
    ::close(fd);
    if (mp == MAP_FAILED || !mp) return false;

    eyeServerPtr_ = mp;
    eyeServerLen_ = mapLen;
    eyeServerIno_ = static_cast<uint64_t>(st.st_ino);
    return true;
}

bool OpenVrRuntime::ensureEyeTransformsCached() {
    if (eyeCalibCached_) return true;
    if (!initialized_ || !fn.GetProjectionMatrix || !fn.GetEyeToHeadTransform) return false;
    eyeProj_[0] = fn.GetProjectionMatrix(ovr::Eye_Left, 0.1f, 100.0f);
    eyeProj_[1] = fn.GetProjectionMatrix(ovr::Eye_Right, 0.1f, 100.0f);
    eyeToHead_[0] = fn.GetEyeToHeadTransform(ovr::Eye_Left);
    eyeToHead_[1] = fn.GetEyeToHeadTransform(ovr::Eye_Right);
    if (!sfIsRigidMat34(eyeToHead_[0].m, 0.5f) || !sfIsRigidMat34(eyeToHead_[1].m, 0.5f)) {
        return false;
    }
    const float dx = eyeToHead_[1].m[0][3] - eyeToHead_[0].m[0][3];
    const float dy = eyeToHead_[1].m[1][3] - eyeToHead_[0].m[1][3];
    const float dz = eyeToHead_[1].m[2][3] - eyeToHead_[0].m[2][3];
    const float ipd = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (ipd >= 0.048f && ipd <= 0.080f) cachedIpdM_ = ipd;
    eyeCalibCached_ = true;
    return true;
}

bool OpenVrRuntime::sampleValveEyeGazeRaw(float outLeftNdc[2], float outRightNdc[2]) {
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

bool OpenVrRuntime::syncEyeTrackingLog(uint64_t nowMonoNs) {
    const char* envLog  = std::getenv("SF_VR_EYETRACKING_LOG");
    const char* envMmap = std::getenv("SF_VR_EYE_SERVER_MMAP");
    const bool explicitLog  = (envLog  && envLog[0]  != '\0');
    const bool explicitMmap = (envMmap && envMmap[0] != '\0');

    std::string targetLog;
    if (explicitLog) {
        targetLog = envLog;
    } else if (explicitMmap) {
        // Synthetic test mmap without an explicit log override uses identity Usercal `(0,0,0), k=1`
        return true;
    } else {
        std::string candHome = joinPath(homeDir(), ".local/share/Steam/logs/eyetracking.txt");
        if (isFile(candHome)) {
            targetLog = candHome;
        } else if (isFile("/home/steamos/.local/share/Steam/logs/eyetracking.txt")) {
            targetLog = "/home/steamos/.local/share/Steam/logs/eyetracking.txt";
        } else {
            return false; // Fail-closed on Steam Frame if `eyetracking.txt` is missing
        }
    }

    struct stat st = {};
    if (::stat(targetLog.c_str(), &st) != 0) {
        return false;
    }

    const uint64_t ino = static_cast<uint64_t>(st.st_ino);
    if (targetLog != eyeLogPath_ || ino != eyeLogIno_ || st.st_size < eyeLogOffset_) {
        eyeLogPath_ = targetLog;
        eyeLogIno_ = ino;
        eyeLogOffset_ = 0;
        eyeLogState_.resetForNewFile();
    }

    if (st.st_size > eyeLogOffset_) {
        int fd = ::open(targetLog.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            // Bound initial catch-up to the last 2 MB if a multi-day log grew huge, while keeping line boundaries
            if (eyeLogOffset_ == 0 && st.st_size > (2LL << 20)) {
                // Read first 4 KB first so we still capture `startup with PID=` at the top of the file!
                char headBuf[4096]{};
                ssize_t hn = ::pread(fd, headBuf, sizeof(headBuf) - 1, 0);
                if (hn > 0) {
                    std::string headStr(headBuf, static_cast<size_t>(hn));
                    size_t lastNl = headStr.rfind('\n');
                    if (lastNl != std::string::npos) eyeLogState_.ingestText(headStr.substr(0, lastNl));
                }
                eyeLogOffset_ = st.st_size - (2LL << 20);
            }
            if (::lseek(fd, eyeLogOffset_, SEEK_SET) == eyeLogOffset_) {
                const size_t toRead = static_cast<size_t>(std::min<off_t>(st.st_size - eyeLogOffset_, 2LL << 20));
                std::string buf(toRead, '\0');
                ssize_t n = ::read(fd, buf.data(), toRead);
                if (n > 0) {
                    buf.resize(static_cast<size_t>(n));
                    // Only consume up to the final complete `\n` so partial mid-flush lines wait for next poll!
                    size_t lastNl = buf.rfind('\n');
                    if (lastNl != std::string::npos) {
                        size_t startOff = 0;
                        if (eyeLogOffset_ > 0 && st.st_size > (2LL << 20) && eyeLogOffset_ == st.st_size - (2LL << 20)) {
                            size_t firstNl = buf.find('\n');
                            if (firstNl != std::string::npos && firstNl < lastNl) startOff = firstNl + 1;
                        }
                        if (lastNl >= startOff) {
                            eyeLogState_.ingestText(buf.substr(startOff, lastNl - startOff));
                        }
                        eyeLogOffset_ += static_cast<off_t>(lastNl + 1);
                    }
                }
            }
            ::close(fd);
        }
    }

    if (explicitLog) {
        return eyeLogState_.hasStartupBanner;
    }

    // Cross-check `startup with PID=` against the running `eyetracking` process (1 Hz cache)
    if (lastEyePidProbeNs_ == 0ULL || nowMonoNs < lastEyePidProbeNs_ ||
        (nowMonoNs - lastEyePidProbeNs_) >= 1000000000ULL) {
        lastEyePidProbeNs_ = nowMonoNs;
        cachedRunningEtPid_ = findProcessByComm("eyetracking");
    }
    if (!eyeLogState_.hasStartupBanner) return false;
    if (cachedRunningEtPid_ > 0 && eyeLogState_.logPid > 0 && eyeLogState_.logPid != cachedRunningEtPid_) {
        // Log file has not yet rolled over to the newly spawned `eyetracking` PID -> force re-read & fail closed
        eyeLogIno_ = 0;
        return false;
    }
    return true;
}

bool OpenVrRuntime::sampleTrustedEyeGaze(TrustedGazeObservation& out) {
    return sampleTrustedEyeGazeInternal(out, /*forTheaterScreen=*/false, /*allowLearning=*/false);
}

bool OpenVrRuntime::sampleTrustedEyeGazeInternal(TrustedGazeObservation& out, bool forTheaterScreen, bool allowLearning) {
    out = TrustedGazeObservation{};
    if (!initialized_) {
        out.forceNeutral = true;
        return false;
    }
    if (!forTheaterScreen || hudTabVisible_) {
        allowLearning = false;
    }

    const uint64_t nowNs    = rtMonoNs();
    const uint64_t nowRawNs = rtMonoRawNs();

    // Sample latest HMD standing pose into SLERP ring so exposure-timestamp alignment stays <1 ms accurate
    ovr::TrackedDevicePose_t curHmdPose{};
    bool haveCurPose = false;
    if (fn.GetDeviceToAbsoluteTrackingPose) {
        fn.GetDeviceToAbsoluteTrackingPose(ovr::TrackingUniverseStanding, 0.0f, &curHmdPose, 1);
        if (curHmdPose.bPoseIsValid && sfIsRigidMat34(curHmdPose.mDeviceToAbsoluteTracking.m)) {
            haveCurPose = true;
            poseRing_.push(nowNs, curHmdPose.mDeviceToAbsoluteTracking.m);
        }
    }

    const bool haveTransforms = ensureEyeTransformsCached();
    if (haveTransforms) {
        for (int e = 0; e < 2; ++e) {
            out.headOrig[e][0] = eyeToHead_[e].m[0][3];
            out.headOrig[e][1] = eyeToHead_[e].m[1][3];
            out.headOrig[e][2] = eyeToHead_[e].m[2][3];
        }
    }

    // Primary Trusted Authority path: `/dev/shm/eye-server.mmap` + exact closed-form `ApplyUsercal` inversion!
    if (haveTransforms && ensureEyeServerMmap(nowNs)) {
        out.independentRaw = true;
        out.calibEpoch = forTheaterScreen ? passiveEyeCalib_.calibEpoch : 1u;

        SfRawEyeServerSample raw{};
        uint64_t sensorAgeNs = 0ULL;
        bool snapOk = false;
        if (sfReadEyeServerMmapSnapshot(eyeServerPtr_, eyeServerLen_, nowRawNs, raw)) {
            sensorAgeNs = (nowRawNs > raw.sampleMonoNs) ? (nowRawNs - raw.sampleMonoNs) : 0ULL;
            snapOk = true;
        } else if (sfReadEyeServerMmapSnapshot(eyeServerPtr_, eyeServerLen_, nowNs, raw)) {
            sensorAgeNs = (nowNs > raw.sampleMonoNs) ? (nowNs - raw.sampleMonoNs) : 0ULL;
            snapOk = true;
        }
        if (!snapOk) {
            // Eye server mapped on Steam Frame, but tracking is inactive / HMD off / torn frame:
            // FAIL-CLOSED to neutral full-quality rendering — NEVER fall back to poisoned Valve runtime gaze!
            out.valid = false;
            out.forceNeutral = true;
            out.confidencePct = 0u;
            out.protectionMarginDeg = 12.0f;
            return false;
        }
        raw.sampleMonoNs = (nowNs > sensorAgeNs) ? (nowNs - sensorAgeNs) : nowNs;
        lastFreshEyeSampleNs_ = nowNs;

        const bool isNewSeq = (raw.seq != lastUnpoisonedSeq_);
        if (isNewSeq || eyeLogPath_.empty()) {
            if (!syncEyeTrackingLog(nowNs)) {
                out.valid = false;
                out.forceNeutral = true;
                out.confidencePct = 0u;
                out.protectionMarginDeg = 12.0f;
                return false;
            }
            if (eyeLogState_.pendingPhysicalRewear) {
                eyeLogState_.pendingPhysicalRewear = false;
                passiveEyeCalib_.onFitChanged(/*fromExplicitEvent=*/true);
                lastValidTrustedObs_    = TrustedGazeObservation{};
                lastValidVrObs_         = TrustedGazeObservation{};
                lastValidBlinkHoldNs_   = 0ULL;
                lastValidVrBlinkHoldNs_ = 0ULL;
            }
            if (eyeLogState_.hasCleanBaseline) {
                if (eyeLogState_.baselineGen != lastAppliedBaselineGen_) {
                    lastAppliedBaselineGen_ = eyeLogState_.baselineGen;
                    passiveEyeCalib_.onBaselineRebased();
                }
            } else if (eyeLogState_.hasCleanMedian) {
                passiveEyeCalib_.setPersonalVisualPrior(eyeLogState_.medianAlphaRad, eyeLogState_.medianBetaRad);
            }
        }
        lastUnpoisonedSeq_ = raw.seq;

        out.sensorSeq          = raw.seq;
        out.baselineGen        = eyeLogState_.baselineGen;
        out.usercalSolves      = eyeLogState_.live.solveCount;
        out.usercalClickRmsDeg = eyeLogState_.live.clickRmsDeg;
        std::memcpy(out.usercalRotL, eyeLogState_.live.eye[0].rotDeg, sizeof(out.usercalRotL));
        std::memcpy(out.usercalRotR, eyeLogState_.live.eye[1].rotDeg, sizeof(out.usercalRotR));
        if (eyeLogState_.hasCleanBaseline) {
            std::memcpy(out.cleanRotL, eyeLogState_.cleanBaseline.eye[0].rotDeg, sizeof(out.cleanRotL));
            std::memcpy(out.cleanRotR, eyeLogState_.cleanBaseline.eye[1].rotDeg, sizeof(out.cleanRotR));
            out.cleanGain[0] = eyeLogState_.cleanBaseline.eye[0].k;
            out.cleanGain[1] = eyeLogState_.cleanBaseline.eye[1].k;
        }

        TrustedGazeObservation& heldObs = forTheaterScreen ? lastValidTrustedObs_ : lastValidVrObs_;
        uint64_t& heldBlinkNs = forTheaterScreen ? lastValidBlinkHoldNs_ : lastValidVrBlinkHoldNs_;

        // Hold output across 2 sensor exposures right after a >1 deg Usercal solve jump so any 1-frame async
        // thread handoff inside `eyetracking` (`0x10dec8`) never causes a transient twitch!
        // Cache `solveHoldActiveSeq_` so repeated 250 Hz polls of the same 15 Hz exposure honor the hold too.
        if (isNewSeq) {
            if (eyeLogState_.solveHoldFrames > 0u) {
                --eyeLogState_.solveHoldFrames;
                solveHoldActiveSeq_ = raw.seq;
            } else if (solveHoldActiveSeq_ == raw.seq) {
                solveHoldActiveSeq_ = 0u;
            }
        }
        if (solveHoldActiveSeq_ == raw.seq && raw.seq != 0u && heldObs.valid) {
            out = heldObs;
            out.isHeld             = true;
            out.sensorSeq          = raw.seq;
            out.sampleMonoNs       = raw.sampleMonoNs;
            out.calibEpoch         = forTheaterScreen ? passiveEyeCalib_.calibEpoch : 1u;
            out.baselineGen        = eyeLogState_.baselineGen;
            out.usercalSolves      = eyeLogState_.live.solveCount;
            out.usercalClickRmsDeg = eyeLogState_.live.clickRmsDeg;
            std::memcpy(out.usercalRotL, eyeLogState_.live.eye[0].rotDeg, sizeof(out.usercalRotL));
            std::memcpy(out.usercalRotR, eyeLogState_.live.eye[1].rotDeg, sizeof(out.usercalRotR));
            out.protectionMarginDeg = std::min(3.0f, std::max(out.protectionMarginDeg, 2.0f));
            return true;
        }

        // 1. Exact closed-form `sfUndoValveUsercal` on `S2C+73/+85` (`p = normalize(R_live^T * diag(1/k_live, 1/k_live, 1) * y)`),
        // 2. Followed by exact per-eye trusted baseline re-application (`b = normalize(diag(k_clean, k_clean, 1) * R_clean * p)`),
        //    preserving L/R differential phoria, optical roll, and non-commuting post-rotation gain `k`!
        for (int e = 0; e < 2; ++e) {
            if (raw.validWeight[e] >= 0.55f) {
                float preDir[3]{};
                if (sfUndoValveUsercal(raw.rawDir[e], eyeLogState_.live.eye[e], preDir)) {
                    if (eyeLogState_.hasCleanBaseline) {
                        float baseDir[3]{};
                        if (sfApplyValveUsercal(preDir, eyeLogState_.cleanBaseline.eye[e], baseDir)) {
                            std::memcpy(raw.rawDir[e], baseDir, sizeof(baseDir));
                        } else {
                            std::memcpy(raw.rawDir[e], preDir, sizeof(preDir));
                        }
                    } else {
                        std::memcpy(raw.rawDir[e], preDir, sizeof(preDir));
                    }
                } else {
                    raw.validWeight[e] = 0.0f;
                }
            }
        }

        float poseAtExp[3][4]{};
        float timingSkewSec = 0.050f;
        if (!poseRing_.lookupAt(raw.sampleMonoNs, poseAtExp, timingSkewSec) && haveCurPose) {
            std::memcpy(poseAtExp, curHmdPose.mDeviceToAbsoluteTracking.m, sizeof(poseAtExp));
            timingSkewSec = (nowNs >= raw.sampleMonoNs)
                ? static_cast<float>(static_cast<double>(nowNs - raw.sampleMonoNs) * 1e-9)
                : 0.006f;
        }

        const float knownDepthM = (forTheaterScreen && allowLearning && lastTheaterDistNs_ != 0ULL &&
                                   nowNs >= lastTheaterDistNs_ && (nowNs - lastTheaterDistNs_) <= 250000000ULL)
                                      ? lastTheaterDistM_
                                      : 0.0f;
        passiveEyeCalib_.ingestSample(raw, poseAtExp, cachedIpdM_, knownDepthM, timingSkewSec,
                                      forTheaterScreen && allowLearning,
                                      haveTransforms ? out.headOrig : nullptr);
        out.calibEpoch = forTheaterScreen ? passiveEyeCalib_.calibEpoch : 1u;
        out.sampleMonoNs = raw.sampleMonoNs;

        const bool leftOk  = (raw.validWeight[0] >= 0.55f);
        const bool rightOk = (raw.validWeight[1] >= 0.55f);
        if (!leftOk && !rightOk) {
            // Natural human blink hold (~160 ms) ONLY while `/dev/shm/eye-server.mmap` is actively streaming (`snapOk`):
            // keeps foveal ring steady across brief blinks without lingering when HMD comes off!
            if (heldObs.valid && heldBlinkNs != 0ULL &&
                nowNs >= heldBlinkNs && (nowNs - heldBlinkNs) <= 160000000ULL) {
                out = heldObs;
                out.isHeld = true;
                out.calibEpoch = forTheaterScreen ? passiveEyeCalib_.calibEpoch : 1u;
                out.protectionMarginDeg = std::min(forTheaterScreen ? 2.75f : 3.5f, out.protectionMarginDeg + 0.50f);
                return true;
            }
            out.valid = false;
            out.forceNeutral = true;
            out.confidencePct = 0u;
            out.protectionMarginDeg = 12.0f;
            return false;
        }

        out.eyeValid[0] = leftOk;
        out.eyeValid[1] = rightOk;

        if (forTheaterScreen) {
            // Evaluate Theater screen calibrated per-eye rays (with passive residual VOR + known-depth kappa refinement).
            // Note: `out.eyeValid[e]` ensures `sampleTheaterOverlay` intersects ONLY genuinely measured eye(s)!
            if (leftOk && rightOk) {
                passiveEyeCalib_.transformEyeRay(0, raw.rawDir[0], out.headDir[0]);
                passiveEyeCalib_.transformEyeRay(1, raw.rawDir[1], out.headDir[1]);
            } else if (leftOk && passiveEyeCalib_.diffInitialized) {
                passiveEyeCalib_.transformEyeRay(0, raw.rawDir[0], out.headDir[0]);
                std::memcpy(out.headDir[1], out.headDir[0], sizeof(out.headDir[1]));
                out.headDir[1][0] -= (cachedIpdM_ / 2.5f);
                (void)sfNormalize3(out.headDir[1]);
            } else if (rightOk && passiveEyeCalib_.diffInitialized) {
                passiveEyeCalib_.transformEyeRay(1, raw.rawDir[1], out.headDir[1]);
                std::memcpy(out.headDir[0], out.headDir[1], sizeof(out.headDir[0]));
                out.headDir[0][0] += (cachedIpdM_ / 2.5f);
                (void)sfNormalize3(out.headDir[0]);
            } else {
                out.valid = false;
                out.forceNeutral = true;
                out.confidencePct = 0u;
                out.protectionMarginDeg = 12.0f;
                return false;
            }
        } else {
            // 3D VR Scene path: strictly decoupled from Theater `passiveEyeCalib_.x[0..3]`!
            // When `hasCleanBaseline` is active, `raw.rawDir[e]` already incorporates exact per-eye `(rotDeg[0..2], k)`.
            auto evalVrRay = [&](const float rDir[3], float outDir[3]) {
                if (eyeLogState_.hasCleanBaseline) {
                    std::memcpy(outDir, rDir, 3u * sizeof(float));
                    (void)sfNormalize3(outDir);
                    return;
                }
                float vrPrior[4] = {0.0f, 0.0f, 0.0f, 0.0f};
                if (eyeLogState_.hasCleanMedian) {
                    vrPrior[0] = eyeLogState_.medianAlphaRad;
                    vrPrior[1] = eyeLogState_.medianBetaRad;
                }
                const float invNegZ = (-rDir[2] > 0.10f) ? (1.0f / (-rDir[2])) : 1.0f;
                SfPassiveEyeCalibrator::evalForwardRay(vrPrior, 0.0f, 0.0f, 0.0f,
                                                       rDir[0] * invNegZ, rDir[1] * invNegZ, outDir);
            };
            if (leftOk && rightOk) {
                evalVrRay(raw.rawDir[0], out.headDir[0]);
                evalVrRay(raw.rawDir[1], out.headDir[1]);
            } else if (leftOk) {
                evalVrRay(raw.rawDir[0], out.headDir[0]);
                std::memcpy(out.headDir[1], out.headDir[0], sizeof(out.headDir[1]));
                out.headDir[1][0] -= (cachedIpdM_ / 2.5f);
                (void)sfNormalize3(out.headDir[1]);
            } else {
                evalVrRay(raw.rawDir[1], out.headDir[1]);
                std::memcpy(out.headDir[0], out.headDir[1], sizeof(out.headDir[0]));
                out.headDir[0][0] += (cachedIpdM_ / 2.5f);
                (void)sfNormalize3(out.headDir[0]);
            }
        }

        float ndc[2][2]{};
        for (int e = 0; e < 2; ++e) {
            const float headPt[3] = {
                eyeToHead_[e].m[0][3] + out.headDir[e][0],
                eyeToHead_[e].m[1][3] + out.headDir[e][1],
                eyeToHead_[e].m[2][3] + out.headDir[e][2],
            };
            if (!sfProjectHeadPointToOpenVrNdc(headPt, eyeToHead_[e].m,
                                               eyeProj_[e].m[0][0], eyeProj_[e].m[1][1],
                                               eyeProj_[e].m[0][2], eyeProj_[e].m[1][2],
                                               ndc[e])) {
                out.valid = false;
                out.forceNeutral = true;
                out.protectionMarginDeg = 12.0f;
                return false;
            }
        }

        // Validity-matched angular discrepancy (degrees) between SRL's gaze and Valve's post-Usercal gaze
        // across ONLY genuinely tracked eye(s) (never averaging stale frozen `valveCalDir` when one eye is 0!).
        float maxEyeDiscDeg = 0.0f;
        for (int e = 0; e < 2; ++e) {
            if (!(e == 0 ? leftOk : rightOk)) continue;
            float ourE[3]   = {out.headDir[e][0], out.headDir[e][1], out.headDir[e][2]};
            float valveE[3] = {raw.valveCalDir[e][0], raw.valveCalDir[e][1], raw.valveCalDir[e][2]};
            if (sfNormalize3(ourE) && sfNormalize3(valveE)) {
                float d = std::max(-1.0f, std::min(1.0f,
                    ourE[0] * valveE[0] + ourE[1] * valveE[1] + ourE[2] * valveE[2]));
                maxEyeDiscDeg = std::max(maxEyeDiscDeg, std::acos(d) * (180.0f / 3.14159265f));
            }
        }
        out.valveDiscrepancyDeg = maxEyeDiscDeg;

        out.leftNdc[0]  = ndc[0][0]; out.leftNdc[1]  = ndc[0][1];
        out.rightNdc[0] = ndc[1][0]; out.rightNdc[1] = ndc[1][1];
        if (forTheaterScreen) {
            const float calTimMargin = passiveEyeCalib_.calibAndTimingMarginDeg();
            const float monoAdd = (leftOk && rightOk) ? 0.0f : 0.45f;
            if (eyeLogState_.hasCleanBaseline) {
                out.protectionMarginDeg = std::min(2.25f, std::min(calTimMargin, 1.35f) + monoAdd);
                out.confidencePct = (leftOk && rightOk) ? 95u : 85u;
            } else {
                out.protectionMarginDeg = std::min(3.00f, std::min(calTimMargin, 2.40f) + monoAdd);
                out.confidencePct = passiveEyeCalib_.confidencePercent();
            }
        } else {
            out.protectionMarginDeg = (leftOk && rightOk) ? 1.0f : 2.5f;
            out.confidencePct = (leftOk && rightOk) ? 95u : 75u;
        }
        out.valid = true;
        out.isHeld = false;
        heldObs = out;
        heldBlinkNs = nowNs;
        return true;
    }

    // Fail-closed on Steam Frame if `/dev/shm/eye-server.mmap` exists on disk (never fall back to poisoned runtime gaze)
    if (isFile(eyeServerMmapPath())) {
        out.valid = false;
        out.forceNeutral = true;
        out.confidencePct = 0u;
        out.protectionMarginDeg = 12.0f;
        return false;
    }

    // Fallback ONLY when `/dev/shm/eye-server.mmap` does not exist on this system (e.g. non-Steam-Frame host / mock test)
    if (!sampleValveEyeGazeRaw(out.leftNdc, out.rightNdc)) {
        out.forceNeutral = true;
        return false;
    }
    if (haveTransforms) {
        for (int e = 0; e < 2; ++e) {
            const float* en = (e == 0) ? out.leftNdc : out.rightNdc;
            float dEye[3]{};
            if (sfUnprojectOpenVrEyeRay(en[0], en[1],
                                        eyeProj_[e].m[0][0], eyeProj_[e].m[1][1],
                                        eyeProj_[e].m[0][2], eyeProj_[e].m[1][2], dEye)) {
                out.headDir[e][0] = eyeToHead_[e].m[0][0] * dEye[0] + eyeToHead_[e].m[0][1] * dEye[1] + eyeToHead_[e].m[0][2] * dEye[2];
                out.headDir[e][1] = eyeToHead_[e].m[1][0] * dEye[0] + eyeToHead_[e].m[1][1] * dEye[1] + eyeToHead_[e].m[1][2] * dEye[2];
                out.headDir[e][2] = eyeToHead_[e].m[2][0] * dEye[0] + eyeToHead_[e].m[2][1] * dEye[1] + eyeToHead_[e].m[2][2] * dEye[2];
                (void)sfNormalize3(out.headDir[e]);
            }
        }
    }
    out.eyeValid[0] = true;
    out.eyeValid[1] = true;
    out.sampleMonoNs = nowNs;
    out.valid = true;
    out.independentRaw = false;
    out.confidencePct = 85u;
    out.protectionMarginDeg = 2.0f;
    return true;
}

bool OpenVrRuntime::sampleEyeGaze(float outLeftNdc[2], float outRightNdc[2]) {
    TrustedGazeObservation obs{};
    if (!sampleTrustedEyeGaze(obs)) return false;
    outLeftNdc[0]  = obs.leftNdc[0];  outLeftNdc[1]  = obs.leftNdc[1];
    outRightNdc[0] = obs.rightNdc[0]; outRightNdc[1] = obs.rightNdc[1];
    return true;
}

void OpenVrRuntime::invalidateTheaterCalibration() {
    // Lifecycle separation (Astra Section 9): overlay show/hide or window drag ONLY invalidates screen geometry &
    // active fixation window, NEVER head-space eye calibration (`passiveEyeCalib_`) or HMD pose history (`poseRing_`)!
    passiveEyeCalib_.clearFixationWindow();
    lastTheaterDistNs_ = 0;
    cachedTheaterHandle_ = 0;
    cachedTheaterKey_.clear();
    basisValid_ = false;
    lastBasisSampleMs_ = -1e9;
    cachedWidthM_ = 0.0f;
    cachedHeightM_ = 0.0f;
}

void OpenVrRuntime::onTrackingUniverseReset() {
    // Standing/Seated recenter changes world frame, NOT eyeball-to-HMD optics!
    poseRing_.clear();
    passiveEyeCalib_.clearFixationWindow();
    lastTheaterDistNs_ = 0;
    invalidateTheaterCalibration();
}

void OpenVrRuntime::onIpdChanged() {
    eyeCalibCached_ = false;
    eyeLogState_.cleanCount = 0u;
    eyeLogState_.cleanHead = 0u;
    eyeLogState_.recoveryStreak = 0u;
    passiveEyeCalib_.onFitChanged();
    invalidateTheaterCalibration();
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
        // Keep `eyetracking.txt` tailing, `poseRing_`, and `passiveEyeCalib_.lastSeq` warm while the user is
        // toggling settings on the SRL Dashboard tab (`allowLearning = false`), so returning to the game
        // resumes immediately with ZERO spurious `calib_epoch` / `protection_margin` resets!
        TrustedGazeObservation warmObs{};
        (void)sampleTrustedEyeGazeInternal(warmObs, /*forTheaterScreen=*/true, /*allowLearning=*/false);
        if (cachedTheaterHandle_ != 0 || basisValid_) {
            invalidateTheaterCalibration();
        }
        return false;
    }
    out.overlayVisible = true;
    out.overlayAppId = appid;
    out.overlayKey = chosenKey;
    if (fn.GetOverlayTextureSize) {
        uint32_t tw = 0u, th = 0u;
        if (fn.GetOverlayTextureSize(ov, &tw, &th) == ovr::VROverlayError_None) {
            out.overlayTexW = tw;
            out.overlayTexH = th;
        }
    }
    ovr::VROverlayHandle_t ovLayer1 = 0;
    {
        std::string l1Key = chosenKey + ".layer1";
        if (fn.FindOverlay(l1Key.c_str(), &ovLayer1) == ovr::VROverlayError_None && ovLayer1 != 0) {
            out.layer1Visible = fn.IsOverlayVisible(ovLayer1);
            if (fn.GetOverlayTextureSize) {
                uint32_t lw = 0u, lh = 0u;
                if (fn.GetOverlayTextureSize(ovLayer1, &lw, &lh) == ovr::VROverlayError_None) {
                    out.layer1TexW = lw;
                    out.layer1TexH = lh;
                }
            }
        }
    }

    const bool handleChanged = (ov != cachedTheaterHandle_ || chosenKey != cachedTheaterKey_);
    if (handleChanged) {
        basisValid_ = false;
    }

    if (!ensureEyeTransformsCached()) {
        return false;
    }

    // 2. Sample Trusted Gaze Authority (`PROT_READ` `/dev/shm/eye-server.mmap` + `sfUndoValveUsercal` + passive calibrator),
    //    which also records the current HMD standing pose into `poseRing_`.
    TrustedGazeObservation obs{};
    const bool gazeOk = sampleTrustedEyeGazeInternal(obs, /*forTheaterScreen=*/true, /*allowLearning=*/true);
    out.independentRaw      = obs.independentRaw;
    out.isHeld              = obs.isHeld;
    out.eyeValid[0]         = obs.eyeValid[0];
    out.eyeValid[1]         = obs.eyeValid[1];
    out.sensorSeq           = obs.sensorSeq;
    out.calibEpoch          = obs.calibEpoch;
    out.baselineGen         = obs.baselineGen;
    out.usercalSolves       = obs.usercalSolves;
    out.confidencePct       = obs.confidencePct;
    out.sampleMonoNs        = obs.sampleMonoNs;
    out.protectionMarginDeg = obs.protectionMarginDeg;
    out.valveDiscrepancyDeg = obs.valveDiscrepancyDeg;
    out.usercalClickRmsDeg  = obs.usercalClickRmsDeg;
    std::memcpy(out.usercalRotL, obs.usercalRotL, sizeof(out.usercalRotL));
    std::memcpy(out.usercalRotR, obs.usercalRotR, sizeof(out.usercalRotR));
    std::memcpy(out.cleanRotL, obs.cleanRotL, sizeof(out.cleanRotL));
    std::memcpy(out.cleanRotR, obs.cleanRotR, sizeof(out.cleanRotR));
    std::memcpy(out.cleanGain, obs.cleanGain, sizeof(out.cleanGain));

    ovr::TrackedDevicePose_t hmdPose{};
    fn.GetDeviceToAbsoluteTrackingPose(ovr::TrackingUniverseStanding, 0.0f, &hmdPose, 1);
    if (!hmdPose.bPoseIsValid || !sfIsRigidMat34(hmdPose.mDeviceToAbsoluteTracking.m)) {
        return false;
    }
    const uint64_t nowNs = rtMonoNs();
    poseRing_.push(nowNs, hmdPose.mDeviceToAbsoluteTracking.m);
    out.poseValid = true;

    if (!gazeOk) {
        return false;
    }
    out.gazeValid = true;
    out.rawLeftNdc[0]  = obs.leftNdc[0];
    out.rawLeftNdc[1]  = obs.leftNdc[1];
    out.rawRightNdc[0] = obs.rightNdc[0];
    out.rawRightNdc[1] = obs.rightNdc[1];

    // 3. Align HMD standing pose to the exact CDSP camera exposure timestamp (`obs.sampleMonoNs`)
    //    so ~6 ms sensor pipeline latency never causes VOR phase swim during head turns!
    float poseM[3][4]{};
    float poseSkewS = 0.0f;
    if (!obs.independentRaw || obs.sampleMonoNs == 0ULL ||
        !poseRing_.lookupAt(obs.sampleMonoNs, poseM, poseSkewS)) {
        std::memcpy(poseM, hmdPose.mDeviceToAbsoluteTracking.m, sizeof(poseM));
    }

    // 4. Intersect ONLY genuinely measured eye ray(s) (`obs.eyeValid[eye]`) with the Gamescope theater overlay
    //    (never averaging a real 4.2m eye hit with a fabricated 2.5m convergence ray when one eye is occluded!).
    struct EyeHit {
        bool valid = false;
        float dist = 0.0f;
        float pt[3] = {};
        float norm[3] = {};
        float orig[3] = {};
        float uv[2] = {};
    } eyeHits[2];

    float eyeWorldOrig[2][3]{};
    float eyeWorldDir[2][3]{};
    bool  eyeRayOk[2] = {false, false};

    for (int eye = 0; eye < 2; ++eye) {
        if (!obs.eyeValid[eye]) continue;
        float wOrig[3] = {
            poseM[0][3] + poseM[0][0] * obs.headOrig[eye][0] + poseM[0][1] * obs.headOrig[eye][1] + poseM[0][2] * obs.headOrig[eye][2],
            poseM[1][3] + poseM[1][0] * obs.headOrig[eye][0] + poseM[1][1] * obs.headOrig[eye][1] + poseM[1][2] * obs.headOrig[eye][2],
            poseM[2][3] + poseM[2][0] * obs.headOrig[eye][0] + poseM[2][1] * obs.headOrig[eye][1] + poseM[2][2] * obs.headOrig[eye][2],
        };
        float wDir[3] = {
            poseM[0][0] * obs.headDir[eye][0] + poseM[0][1] * obs.headDir[eye][1] + poseM[0][2] * obs.headDir[eye][2],
            poseM[1][0] * obs.headDir[eye][0] + poseM[1][1] * obs.headDir[eye][1] + poseM[1][2] * obs.headDir[eye][2],
            poseM[2][0] * obs.headDir[eye][0] + poseM[2][1] * obs.headDir[eye][1] + poseM[2][2] * obs.headDir[eye][2],
        };
        if (!sfNormalize3(wDir)) continue;
        std::memcpy(eyeWorldOrig[eye], wOrig, sizeof(wOrig));
        std::memcpy(eyeWorldDir[eye], wDir, sizeof(wDir));
        eyeRayOk[eye] = true;

        ovr::VROverlayIntersectionParams_t params{
            {wOrig[0], wOrig[1], wOrig[2]},
            {wDir[0], wDir[1], wDir[2]},
            ovr::TrackingUniverseStanding,
        };
        ovr::VROverlayIntersectionResults_t res{};
        if (fn.ComputeOverlayIntersection(ov, &params, &res) && res.fDistance > 0.05f && res.fDistance < 250.0f &&
            std::isfinite(res.vUVs.v[0]) && std::isfinite(res.vUVs.v[1])) {
            eyeHits[eye].valid = true;
            eyeHits[eye].dist = res.fDistance;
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
        // Off-screen gaze continuation: the user's eyes ARE tracked, they simply glanced past the TV bezel!
        // Project the live 3D cyclopean gaze ray onto our cached 3D screen plane so foveal coverage tapers
        // smoothly across the bezel down to 0% 1x1 (100% coarse VRS) instead of spiking to 100% 1x1!
        if (!basisValid_ || cachedTheaterHandle_ != ov || cachedWidthM_ <= 0.05f || cachedHeightM_ <= 0.05f ||
            (!eyeRayOk[0] && !eyeRayOk[1])) {
            return false;
        }
        int rCnt = 0;
        float cycOrig[3] = {0.0f, 0.0f, 0.0f};
        float cycDir[3]  = {0.0f, 0.0f, 0.0f};
        for (int e = 0; e < 2; ++e) {
            if (!eyeRayOk[e]) continue;
            cycOrig[0] += eyeWorldOrig[e][0]; cycOrig[1] += eyeWorldOrig[e][1]; cycOrig[2] += eyeWorldOrig[e][2];
            cycDir[0]  += eyeWorldDir[e][0];  cycDir[1]  += eyeWorldDir[e][1];  cycDir[2]  += eyeWorldDir[e][2];
            ++rCnt;
        }
        if (rCnt == 0 || !sfNormalize3(cycDir)) return false;
        const float invR = 1.0f / static_cast<float>(rCnt);
        cycOrig[0] *= invR; cycOrig[1] *= invR; cycOrig[2] *= invR;

        std::memcpy(out.eyeOrigin, cycOrig, sizeof(out.eyeOrigin));
        std::memcpy(out.gazeDir, cycDir, sizeof(out.gazeDir));
        std::memcpy(out.screenOrigin, cachedPlaneOrigin_, sizeof(out.screenOrigin));
        for (int k = 0; k < 3; ++k) {
            out.screenAxisU[k] = cachedRightUnit_[k] * cachedWidthM_;
            out.screenAxisV[k] = -cachedUpUnit_[k] * cachedHeightM_;
        }

        float uOff = -5.0f, vOff = -5.0f;
        if (sfSolveScreenPlaneUV(out.eyeOrigin, out.gazeDir,
                                 out.screenOrigin, out.screenAxisU, out.screenAxisV, uOff, vOff)) {
            uOff = std::max(-5.5f, std::min(6.5f, uOff));
            vOff = std::max(-5.5f, std::min(6.5f, vOff));
        }
        out.gazeGameUV[0] = uOff;
        out.gazeGameUV[1] = vOff;

        out.contentRect[0] = 0.0f; out.contentRect[1] = 0.0f;
        out.contentRect[2] = 1.0f; out.contentRect[3] = 1.0f;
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
                        return false;
                    }
                }
            }
        }
        out.mappingValid = true;
        return true;
    }

    float hitPt[3] = {0.0f, 0.0f, 0.0f};
    float hitNorm[3] = {0.0f, 0.0f, 0.0f};
    float uvSum[2] = {0.0f, 0.0f};
    float distSum = 0.0f;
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
        distSum += eyeHits[eye].dist;
        ++hits;
    }

    const float invHits = 1.0f / static_cast<float>(hits);
    hitPt[0] *= invHits; hitPt[1] *= invHits; hitPt[2] *= invHits;
    hitNorm[0] *= invHits; hitNorm[1] *= invHits; hitNorm[2] *= invHits;
    // Store optical-axis Z depth `-headHit.z` (rather than slant distance) so `B / Z` vergence disparity is exact!
    const float dvx = hitPt[0] - poseM[0][3];
    const float dvy = hitPt[1] - poseM[1][3];
    const float dvz = hitPt[2] - poseM[2][3];
    const float opticalDepthM = -(poseM[0][2] * dvx + poseM[1][2] * dvy + poseM[2][2] * dvz);
    lastTheaterDistM_  = (opticalDepthM >= 0.35f) ? opticalDepthM : (distSum * invHits);
    lastTheaterDistNs_ = nowNs;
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
        bool haveSubrect = false;
        if (fn.GetOverlayTextureBounds(ov, &b) == ovr::VROverlayError_None) {
            float u0 = std::min(b.uMin, b.uMax), u1 = std::max(b.uMin, b.uMax);
            float v0 = std::min(b.vMin, b.vMax), v1 = std::max(b.vMin, b.vMax);
            haveSubrect = (u1 - u0 > 0.05f && v1 - v0 > 0.05f &&
                           (std::fabs(u0) > 1e-3f || std::fabs(v0) > 1e-3f ||
                            std::fabs(u1 - 1.0f) > 1e-3f || std::fabs(v1 - 1.0f) > 1e-3f));
        }
        if (!haveSubrect && out.layer1Visible && ovLayer1 != 0 &&
            fn.GetOverlayTextureBounds(ovLayer1, &b) == ovr::VROverlayError_None) {
            float u0 = std::min(b.uMin, b.uMax), u1 = std::max(b.uMin, b.uMax);
            float v0 = std::min(b.vMin, b.vMax), v1 = std::max(b.vMin, b.vMax);
            haveSubrect = (u1 - u0 > 0.05f && v1 - v0 > 0.05f &&
                           (std::fabs(u0) > 1e-3f || std::fabs(v0) > 1e-3f ||
                            std::fabs(u1 - 1.0f) > 1e-3f || std::fabs(v1 - 1.0f) > 1e-3f));
        }
        if (haveSubrect) {
            float u0 = std::min(b.uMin, b.uMax), u1 = std::max(b.uMin, b.uMax);
            float v0 = std::min(b.vMin, b.vMax), v1 = std::max(b.vMin, b.vMax);
            if (!sfMapSubrectScreenBasis(u0, v0, u1, v1,
                                         out.gazeGameUV[0], out.gazeGameUV[1],
                                         out.screenOrigin, out.screenAxisU, out.screenAxisV)) {
                out.mappingValid = false;
                return false;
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

bool OpenVrRuntime::setAutoLaunch(bool enable, std::string& err) {
    if (!initialized_ || !fn.SetApplicationAutoLaunch) {
        err = "SteamVR not connected";
        return false;
    }
    ovr::EVRApplicationError ae = fn.SetApplicationAutoLaunch(kAppKey, enable);
    if (ae != ovr::VRApplicationError_None) {
        err = strfmt("IVRApplications::SetApplicationAutoLaunch error=%d", static_cast<int>(ae));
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
