#include "theater_session.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "hud_app.h"
#include "util.h"

namespace sfhud {

namespace {

uint64_t monoNowNs() {
    timespec ts{0, 0};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

bool pidAlive(uint32_t pid) {
    if (pid == 0u) return false;
    return kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM;
}

}  // namespace

std::string formatFlatLiveIni(const SfFlatConfig& c) {
    return strfmt(
        "version=%u\n"
        "enabled=%d\n"
        "mode=%s\n"
        "eyetrack=%d\n"
        "fovea_deg=%.1f\n"
        "mid_deg=%.1f\n"
        "max_fragment=%u\n"
        "fps_limit=%u\n"
        "upscale=%u\n"
        "sharp_tier=%u\n"
        "upscale_fxaa=%d\n"
        "debug=%d\n",
        c.version,
        c.enabled ? 1 : 0,
        sfFlatModeName(c.mode),
        c.eyetrack ? 1 : 0,
        static_cast<double>(c.foveaDeg),
        static_cast<double>(c.midDeg),
        c.maxFragment >= 4u ? 4u : 2u,
        c.fpsLimit,
        static_cast<unsigned>(c.upscale <= 2u ? c.upscale : 0u),
        static_cast<unsigned>(c.sharpTier <= 2u ? c.sharpTier : 1u),
        c.upscaleFxaa ? 1 : 0,
        c.debug ? 1 : 0);
}

SfFlatConfig readFlatLiveConfig(const HudPaths& paths, uint32_t appid) {
    SfFlatConfig cfg{};
    cfg.enabled = true;
    cfg.mode = SF_FLAT_MODE_THEATER_VRS;
    cfg.eyetrack = true;
    cfg.foveaDeg = 13.0f;
    cfg.midDeg = 24.0f;
    cfg.maxFragment = 2u;
    std::string text;
    if (appid != 0u && readFile(paths.flatLiveHost(appid), text)) {
        sfParseFlatConfigIni(text.data(), text.size(), cfg);
    }
    return cfg;
}

bool writeFlatLiveConfig(const HudPaths& paths, uint32_t appid, const SfFlatConfig& cfg, std::string* err) {
    if (appid == 0u) return false;
    SfFlatConfig clamped = cfg;
    sfClampFlatConfig(clamped);
    std::string dir = paths.flatAppDirHost(appid);
    mkdirs(dir, 0755);
    return writeFileAtomic(paths.flatLiveHost(appid), formatFlatLiveIni(clamped), 0644, err);
}

FlatLayerTelemetry readFlatLayerTelemetry(const HudPaths& paths, uint32_t appid) {
    FlatLayerTelemetry out{};
    if (appid == 0u) return out;
    std::string dir = paths.flatAppDirHost(appid);
    if (!isDir(dir)) return out;

    std::string bestPath;
    double bestMtime = -1.0;
    for (const std::string& f : listDir(dir)) {
        if (!startsWith(f, "status_") || !endsWith(f, ".json")) continue;
        std::string full = joinPath(dir, f);
        struct stat st{};
        if (stat(full.c_str(), &st) != 0) continue;
        double mt = static_cast<double>(st.st_mtim.tv_sec) + static_cast<double>(st.st_mtim.tv_nsec) * 1e-9;
        if (mt > bestMtime) {
            bestMtime = mt;
            bestPath = full;
        }
    }
    if (bestPath.empty()) return out;

    timespec nowTs{};
    clock_gettime(CLOCK_REALTIME, &nowTs);
    double nowReal = static_cast<double>(nowTs.tv_sec) + static_cast<double>(nowTs.tv_nsec) * 1e-9;
    std::string text;
    Json j;
    if (!readFile(bestPath, text) || !Json::parse(text, j) || !j.isObject()) return out;

    out.valid = true;
    out.ageSec = std::max(0.0, nowReal - bestMtime);
    out.appid = static_cast<uint32_t>(j.get("appid").asNumber(appid));
    out.pid = static_cast<uint32_t>(j.get("pid").asNumber(0));
    out.mode = j.get("mode").asString("off");
    out.reason = j.get("reason").asString("");
    out.enabled = j.get("enabled").asBool(false);
    out.debug = j.get("debug").asBool(false);
    out.vrsCapable = j.get("vrs_capable").asBool(false);
    out.applicationVrs = j.get("application_vrs").asBool(false);
    out.gpl = j.get("gpl").asBool(false);
    const Json& sw = j.get("swapchain");
    if (sw.size() >= 2) {
        out.swapW = static_cast<uint32_t>(sw.at(0).asNumber(0));
        out.swapH = static_cast<uint32_t>(sw.at(1).asNumber(0));
    }
    const Json& se = j.get("scene_extent");
    if (se.size() >= 2) {
        out.sceneW = static_cast<uint32_t>(se.at(0).asNumber(0));
        out.sceneH = static_cast<uint32_t>(se.at(1).asNumber(0));
    }
    const Json& ri = j.get("rate_image");
    if (ri.size() >= 2) {
        out.rateW = static_cast<uint32_t>(ri.at(0).asNumber(0));
        out.rateH = static_cast<uint32_t>(ri.at(1).asNumber(0));
    }
    out.fpsLimit = static_cast<uint32_t>(j.get("fps_limit").asNumber(0));
    out.presentFps = j.get("present_fps").asNumber(0.0);
    out.gpuMs = j.get("gpu_ms").asNumber(0.0);
    out.gazeAgeMs = j.get("gaze_age_ms").asNumber(0.0);
    out.cpuMapUs = j.get("cpu_map_us").asNumber(0.0);
    out.renderingInstances = static_cast<uint64_t>(j.get("rendering_instances").asNumber(0));
    out.selectedInstances = static_cast<uint64_t>(j.get("selected_instances").asNumber(0));
    out.secondaryInstances = static_cast<uint64_t>(j.get("secondary_instances").asNumber(0));
    out.mapUploads = static_cast<uint64_t>(j.get("map_uploads").asNumber(0));
    out.debugRingDraws = static_cast<uint64_t>(j.get("debug_ring_draws").asNumber(0));
    out.neutralFallbacks = static_cast<uint64_t>(j.get("neutral_fallbacks").asNumber(0));
    out.cov1x1 = j.get("coverage_1x1").asNumber(1.0);
    out.cov2x2 = j.get("coverage_2x2").asNumber(0.0);
    out.cov4x4 = j.get("coverage_4x4").asNumber(0.0);
    return out;
}

FlatLayerTelemetry readNewestFlatLayerTelemetry(const HudPaths& paths, double maxAgeSec) {
    FlatLayerTelemetry best{};
    std::string flatRoot = joinPath(paths.sharedHost(), "flat");
    if (!isDir(flatRoot)) return best;
    for (const std::string& appEntry : listDir(flatRoot)) {
        long id = 0;
        if (!parseInt(appEntry, id) || id <= 0) continue;
        FlatLayerTelemetry cand = readFlatLayerTelemetry(paths, static_cast<uint32_t>(id));
        if (cand.valid && cand.ageSec <= maxAgeSec && (!best.valid || cand.ageSec < best.ageSec)) {
            best = cand;
        }
    }
    return best;
}

FlatSessionManager::~FlatSessionManager() { closeAll(); }

void FlatSessionManager::closeActive() {
    if (theaterLeaseActive_ && hasLastPaths_) {
        revokeTheaterCompositorLease(lastPaths_);
        theaterLeaseActive_ = false;
    }
    if (active_.shmPtr) {
        SfTheaterGazePacket zero{};
        zero.magic = kSfTheaterGazeMagic;
        zero.version = kSfTheaterGazeVersion;
        zero.size = kSfTheaterGazeSize;
        zero.sessionNonce = active_.nonce;
        zero.appid = active_.appid;
        zero.flags = 0u;
        sfWriteTheaterGazePacket(active_.shmPtr, zero);
        munmap(active_.shmPtr, sizeof(SfTheaterGazePacket));
    }
    if (active_.shmFd >= 0) close(active_.shmFd);
    active_ = ActiveMapping{};
}

void FlatSessionManager::closeAll() { closeActive(); }

void FlatSessionManager::resetTrackingState() {
    active_.hasPrevGaze = false;
    active_.prevGazeNs = 0ULL;
    active_.velVec[0] = active_.velVec[1] = active_.velVec[2] = 0.0f;
    active_.smoothSpeedDegS = 0.0f;
    active_.hasHeldSample = false;
    active_.lastValidHoldNs = 0ULL;
    if (active_.valid) active_.mapGen++;
}

void FlatSessionManager::revokeApp(const HudPaths& paths, uint32_t appid) {
    lastPaths_ = paths;
    hasLastPaths_ = true;
    if (active_.valid && active_.appid == appid) {
        closeActive();
    }
    revokeTheaterCompositorLease(paths);
    theaterLeaseActive_ = false;
    std::string dir = paths.flatAppDirHost(appid);
    if (!isDir(dir)) return;
    for (const std::string& f : listDir(dir)) {
        if (startsWith(f, "gaze_") && endsWith(f, ".bin")) {
            std::string gp = joinPath(dir, f);
            int fd = open(gp.c_str(), O_RDWR | O_CLOEXEC);
            if (fd >= 0) {
                struct stat st{};
                if (fstat(fd, &st) == 0 && st.st_size >= static_cast<off_t>(sizeof(SfTheaterGazePacket))) {
                    void* mp = mmap(nullptr, sizeof(SfTheaterGazePacket), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
                    if (mp != MAP_FAILED) {
                        SfTheaterGazePacket zero{};
                        zero.magic = kSfTheaterGazeMagic;
                        zero.version = kSfTheaterGazeVersion;
                        zero.size = kSfTheaterGazeSize;
                        zero.appid = appid;
                        zero.flags = 0u;
                        sfWriteTheaterGazePacket(static_cast<SfTheaterGazePacket*>(mp), zero);
                        munmap(mp, sizeof(SfTheaterGazePacket));
                    }
                }
                close(fd);
            }
        } else if (startsWith(f, "gaze_diag_") && endsWith(f, ".json")) {
            unlink(joinPath(dir, f).c_str());
        }
    }
}

void FlatSessionManager::discoverActiveSession(const HudPaths& paths, const ProfilesDb& db, SteamVrBridge* vr) {
    // Verify current active mapping is still alive & authorized
    if (active_.valid) {
        std::string lo = db.lastKnownLaunchOptions(active_.appid);
        bool authorized = lo.find("SF_VR_ENABLE_FLAT_VRS=1") != std::string::npos;
        std::string sessFile = joinPath(paths.flatAppDirHost(active_.appid),
                                        strfmt("session_%u_%llx.json", active_.pid, static_cast<unsigned long long>(active_.nonce)));
        if (!authorized || (!active_.syntheticTest && !pidAlive(active_.pid)) || !isFile(sessFile)) {
            closeActive();
        } else {
            // Refresh swapchain dimensions/generation if game resized window
            std::string stext;
            Json sj;
            if (readFile(sessFile, stext) && Json::parse(stext, sj) && sj.isObject()) {
                uint64_t newGen = static_cast<uint64_t>(sj.get("swapchain_gen").asNumber(static_cast<double>(active_.swapchainGen)));
                uint32_t nw = static_cast<uint32_t>(sj.get("width").asNumber(active_.width));
                uint32_t nh = static_cast<uint32_t>(sj.get("height").asNumber(active_.height));
                if (newGen != active_.swapchainGen || nw != active_.width || nh != active_.height) {
                    active_.swapchainGen = newGen;
                    active_.width = nw;
                    active_.height = nh;
                    resetTrackingState();
                    if (vr) vr->invalidateTheaterCalibration();
                }
            }
            return;
        }
    }

    std::string flatRoot = joinPath(paths.sharedHost(), "flat");
    if (!isDir(flatRoot)) return;

    for (const std::string& appEntry : listDir(flatRoot)) {
        long parsedId = 0;
        if (!parseInt(appEntry, parsedId) || parsedId <= 0) continue;
        uint32_t appid = static_cast<uint32_t>(parsedId);
        std::string lo = db.lastKnownLaunchOptions(appid);
        if (lo.find("SF_VR_ENABLE_FLAT_VRS=1") == std::string::npos) continue;

        std::string appDir = joinPath(flatRoot, appEntry);
        for (const std::string& sf : listDir(appDir)) {
            if (!startsWith(sf, "session_") || !endsWith(sf, ".json")) continue;
            std::string fullSess = joinPath(appDir, sf);
            std::string text;
            Json j;
            if (!readFile(fullSess, text) || !Json::parse(text, j) || !j.isObject()) continue;
            uint32_t pid = static_cast<uint32_t>(j.get("pid").asNumber(0));
            bool synth = j.get("synthetic_test").asBool(false);
            if (!synth && !pidAlive(pid)) {
                unlink(fullSess.c_str());
                continue;
            }
            std::string nonceHex = j.get("nonce").asString("");
            uint64_t nonce = 0ULL;
            if (!nonceHex.empty()) {
                char* end = nullptr;
                nonce = std::strtoull(nonceHex.c_str(), &end, 16);
            }
            if (nonce == 0ULL) {
                nonce = static_cast<uint64_t>(j.get("nonce_u64").asNumber(0));
            }
            uint32_t w = static_cast<uint32_t>(j.get("width").asNumber(0));
            uint32_t h = static_cast<uint32_t>(j.get("height").asNumber(0));
            uint64_t scGen = static_cast<uint64_t>(j.get("swapchain_gen").asNumber(0));
            if (nonce == 0ULL || w < 320u || h < 240u) continue;

            std::string gazeFile = joinPath(appDir, strfmt("gaze_%llx.bin", static_cast<unsigned long long>(nonce)));
            int fd = open(gazeFile.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
            if (fd < 0) continue;
            if (ftruncate(fd, static_cast<off_t>(sizeof(SfTheaterGazePacket))) != 0) {
                close(fd);
                continue;
            }
            void* mp = mmap(nullptr, sizeof(SfTheaterGazePacket), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (mp == MAP_FAILED) {
                close(fd);
                continue;
            }

            active_.valid = true;
            active_.appid = appid;
            active_.pid = pid;
            active_.nonce = nonce;
            active_.swapchainGen = scGen;
            active_.width = w;
            active_.height = h;
            active_.syntheticTest = synth;
            active_.shmFd = fd;
            active_.shmPtr = static_cast<SfTheaterGazePacket*>(mp);
            active_.cfg = readFlatLiveConfig(paths, appid);
            active_.cfgGen = 1u;
            active_.mapGen = 1u;
            active_.appDir = appDir;
            active_.lastDiagWriteMs = -1e9;
            return;
        }
    }
}

void FlatSessionManager::syncTheaterCompositorLease(double nowMs, const HudPaths& paths, bool overlayVisible) {
    const bool wantActive = active_.valid && active_.cfg.enabled &&
                            (active_.cfg.upscale == SF_THEATER_UPSCALE_CALM ||
                             active_.cfg.upscale == SF_THEATER_UPSCALE_CRISP) &&
                            overlayVisible;
    if (!wantActive) {
        if (theaterLeaseActive_) {
            revokeTheaterCompositorLease(paths);
            theaterLeaseActive_ = false;
            lastThLeaseWriteMs_ = nowMs;
        }
        return;
    }

    const uint8_t upMode = active_.cfg.upscale;
    const uint8_t sTier  = (active_.cfg.sharpTier <= 2u) ? active_.cfg.sharpTier : 1u;
    const bool fxaa      = active_.cfg.upscaleFxaa;
    const bool hud       = active_.cfg.debug;
    if (theaterLeaseActive_ && upMode == lastThUpscale_ && sTier == lastThSharp_ &&
        fxaa == lastThFxaa_ && hud == lastThHud_ && (nowMs - lastThLeaseWriteMs_) < 420.0) {
        return;
    }

    uint32_t expW = (lastSample_.layer1Visible && lastSample_.layer1TexW > 0u)
                        ? lastSample_.layer1TexW
                        : (lastSample_.overlayTexW > 0u ? lastSample_.overlayTexW : active_.width);
    uint32_t expH = (lastSample_.layer1Visible && lastSample_.layer1TexH > 0u)
                        ? lastSample_.layer1TexH
                        : (lastSample_.overlayTexH > 0u ? lastSample_.overlayTexH : active_.height);
    uint16_t w16 = static_cast<uint16_t>(expW > 65535u ? 65535u : expW);
    uint16_t h16 = static_cast<uint16_t>(expH > 65535u ? 65535u : expH);

    lastThUpscale_ = upMode;
    lastThSharp_   = sTier;
    lastThFxaa_    = fxaa;
    lastThHud_     = hud;
    lastThLeaseWriteMs_ = nowMs;
    theaterLeaseActive_ = writeTheaterCompositorLease(
        paths, active_.appid, active_.syntheticTest ? 0u : active_.pid, active_.nonce,
        w16, h16, upMode, sTier, true, fxaa, hud);
}

void FlatSessionManager::publishGazeTick(double nowMs, const HudPaths& paths, SteamVrBridge* vr) {
    if (!active_.valid || !active_.shmPtr) return;

    const uint64_t sampleMonoNs = monoNowNs();
    TheaterOverlaySample samp{};
    if (vr && vr->connected()) {
        vr->sampleTheaterOverlay(active_.appid, samp);
    }
    const bool genuineLiveSample = samp.gazeValid && samp.poseValid && samp.overlayVisible &&
                                   samp.mappingValid && !samp.isHeld;
    if (genuineLiveSample) {
        active_.heldSample = samp;
        active_.lastValidHoldNs = sampleMonoNs;
        active_.hasHeldSample = true;
    } else if (!(samp.gazeValid && samp.poseValid && samp.overlayVisible && samp.mappingValid) &&
               samp.overlayVisible && active_.hasHeldSample && sampleMonoNs >= active_.lastValidHoldNs &&
               (sampleMonoNs - active_.lastValidHoldNs) <= 160000000ULL) {
        // Single bounded (<160 ms) hold from the last genuine live exposure (never stacking onto runtime holds!)
        samp = active_.heldSample;
        samp.isHeld = true;
        samp.protectionMarginDeg = std::min(2.75f, samp.protectionMarginDeg + 0.50f);
    } else if (!samp.overlayVisible) {
        active_.hasHeldSample = false;
    }
    lastSample_ = samp;

    SfTheaterGazePacket pkt{};
    pkt.magic = kSfTheaterGazeMagic;
    pkt.version = kSfTheaterGazeVersion;
    pkt.size = kSfTheaterGazeSize;
    pkt.sessionNonce = active_.nonce;
    pkt.sampleMonoNs = sampleMonoNs;
    pkt.appid = active_.appid;
    pkt.renderWidth = active_.width;
    pkt.renderHeight = active_.height;
    pkt.swapchainGeneration = active_.swapchainGen;
    pkt.configGeneration = active_.cfgGen;
    pkt.mappingGeneration = active_.mapGen;
    pkt.maxFragmentSize = active_.cfg.maxFragment >= 4u ? 4u : 2u;

    uint32_t flags = SF_THEATER_FLAG_SESSION_AUTHORIZED;
    if (active_.cfg.enabled && active_.cfg.mode == SF_FLAT_MODE_THEATER_VRS) {
        flags |= SF_THEATER_FLAG_ENABLED;
    }
    if (samp.gazeValid)      flags |= SF_THEATER_FLAG_GAZE_VALID;
    if (samp.poseValid)      flags |= SF_THEATER_FLAG_POSE_VALID;
    if (samp.overlayVisible) flags |= SF_THEATER_FLAG_OVERLAY_VISIBLE;
    if (samp.mappingValid)   flags |= SF_THEATER_FLAG_MAPPING_VALID;
    if (active_.syntheticTest) flags |= SF_THEATER_FLAG_SYNTHETIC_TEST;
    pkt.flags = flags;

    std::memcpy(pkt.gazeUV, samp.gazeGameUV, sizeof(pkt.gazeUV));
    std::memcpy(pkt.eyeOrigin, samp.eyeOrigin, sizeof(pkt.eyeOrigin));
    std::memcpy(pkt.gazeDirection, samp.gazeDir, sizeof(pkt.gazeDirection));
    std::memcpy(pkt.screenOrigin, samp.screenOrigin, sizeof(pkt.screenOrigin));
    std::memcpy(pkt.screenAxisU, samp.screenAxisU, sizeof(pkt.screenAxisU));
    std::memcpy(pkt.screenAxisV, samp.screenAxisV, sizeof(pkt.screenAxisV));
    std::memcpy(pkt.contentRect, samp.contentRect, sizeof(pkt.contentRect));

    // Feed-forward gaze velocity lead (~12 ms lookahead, 18 deg/s deadzone, <= 2.5 deg cap).
    // Uses exact 2x2 Gram-matrix plane projection (`sfSolveScreenPlaneUV`), deduplicates strictly by
    // sensor sequence (`samp.sensorSeq`), and freezes prediction during held exposures or state transitions.
    const uint8_t curEyeMask = (samp.eyeValid[0] ? 1u : 0u) | (samp.eyeValid[1] ? 2u : 0u);
    if (samp.calibEpoch != active_.lastCalibEpoch ||
        samp.baselineGen != active_.lastBaselineGen ||
        (curEyeMask != 0u && active_.lastEyeMask != 0u && curEyeMask != active_.lastEyeMask)) {
        active_.lastCalibEpoch = samp.calibEpoch;
        active_.lastBaselineGen = samp.baselineGen;
        active_.lastEyeMask = curEyeMask;
        active_.hasPrevGaze = false;
        active_.smoothSpeedDegS = 0.0f;
        active_.velVec[0] = active_.velVec[1] = active_.velVec[2] = 0.0f;
    } else if (curEyeMask != 0u) {
        active_.lastEyeMask = curEyeMask;
    }

    const uint64_t obsNs = (samp.sampleMonoNs != 0ULL) ? samp.sampleMonoNs : sampleMonoNs;
    const bool newSensorSample = !samp.isHeld &&
                                 ((samp.sensorSeq != 0u)
                                      ? (samp.sensorSeq != active_.lastSensorSeq)
                                      : ((samp.sampleMonoNs == 0ULL) || (obsNs != active_.lastSampleMonoNs)));

    if (samp.gazeValid && samp.poseValid && samp.overlayVisible && samp.mappingValid) {
        if (samp.isHeld) {
            // Decay velocity smoothly during brief blink/solve holds without creating synthetic velocity spikes
            active_.smoothSpeedDegS *= 0.75f;
            active_.velVec[0] *= 0.75f;
            active_.velVec[1] *= 0.75f;
            active_.velVec[2] *= 0.75f;
        } else if (newSensorSample) {
            if (active_.hasPrevGaze && obsNs > active_.prevGazeNs) {
                double dt = static_cast<double>(obsNs - active_.prevGazeNs) * 1e-9;
                if (dt >= 0.0012 && dt <= 0.120) {
                    float invDt = static_cast<float>(1.0 / dt);
                    active_.velVec[0] = 0.45f * ((samp.gazeDir[0] - active_.prevGazeDir[0]) * invDt) + 0.55f * active_.velVec[0];
                    active_.velVec[1] = 0.45f * ((samp.gazeDir[1] - active_.prevGazeDir[1]) * invDt) + 0.55f * active_.velVec[1];
                    active_.velVec[2] = 0.45f * ((samp.gazeDir[2] - active_.prevGazeDir[2]) * invDt) + 0.55f * active_.velVec[2];

                    float vgDot = active_.velVec[0] * samp.gazeDir[0] +
                                  active_.velVec[1] * samp.gazeDir[1] +
                                  active_.velVec[2] * samp.gazeDir[2];
                    float tang[3] = {
                        active_.velVec[0] - vgDot * samp.gazeDir[0],
                        active_.velVec[1] - vgDot * samp.gazeDir[1],
                        active_.velVec[2] - vgDot * samp.gazeDir[2],
                    };
                    float tangRadS = std::sqrt(tang[0] * tang[0] + tang[1] * tang[1] + tang[2] * tang[2]);
                    active_.smoothSpeedDegS = std::min(700.0f, tangRadS * (180.0f / 3.14159265f));
                } else {
                    active_.smoothSpeedDegS = 0.0f;
                    active_.velVec[0] = active_.velVec[1] = active_.velVec[2] = 0.0f;
                }
            }
            std::memcpy(active_.prevGazeDir, samp.gazeDir, sizeof(active_.prevGazeDir));
            active_.prevGazeNs = obsNs;
            active_.lastSampleMonoNs = obsNs;
            active_.lastSensorSeq = samp.sensorSeq;
            active_.hasPrevGaze = true;
        }

        float effSpeed = samp.isHeld ? 0.0f : std::max(0.0f, active_.smoothSpeedDegS - 18.0f);
        if (effSpeed > 0.0f) {
            float vgDot = active_.velVec[0] * samp.gazeDir[0] +
                          active_.velVec[1] * samp.gazeDir[1] +
                          active_.velVec[2] * samp.gazeDir[2];
            float tang[3] = {
                active_.velVec[0] - vgDot * samp.gazeDir[0],
                active_.velVec[1] - vgDot * samp.gazeDir[1],
                active_.velVec[2] - vgDot * samp.gazeDir[2],
            };
            if (sfNormalize3(tang)) {
                float leadRad = std::min(0.04363f, effSpeed * (3.14159265f / 180.0f) * 0.012f);  // <= 2.5 deg
                float cL = std::cos(leadRad), sL = std::sin(leadRad);
                float pred[3] = {
                    cL * samp.gazeDir[0] + sL * tang[0],
                    cL * samp.gazeDir[1] + sL * tang[1],
                    cL * samp.gazeDir[2] + sL * tang[2],
                };
                float predU = 0.0f, predV = 0.0f;
                if (sfNormalize3(pred) &&
                    sfSolveScreenPlaneUV(samp.eyeOrigin, pred, samp.screenOrigin,
                                         samp.screenAxisU, samp.screenAxisV, predU, predV) &&
                    predU >= -5.5f && predU <= 6.5f && predV >= -5.5f && predV <= 6.5f) {
                    std::memcpy(pkt.gazeDirection, pred, sizeof(pkt.gazeDirection));
                    pkt.gazeUV[0] = predU;
                    pkt.gazeUV[1] = predV;
                }
            }
        }
    } else {
        active_.hasPrevGaze = false;
        active_.smoothSpeedDegS = 0.0f;
        active_.velVec[0] = active_.velVec[1] = active_.velVec[2] = 0.0f;
    }

    const float marginDeg = std::max(1.0f, std::min(3.0f, samp.protectionMarginDeg));
    pkt.cosFovea = sfCosDegClamped(active_.cfg.foveaDeg + marginDeg);
    pkt.cosMid = sfCosDegClamped(std::max(active_.cfg.foveaDeg + 9.0f, active_.cfg.midDeg) + marginDeg);

    sfWriteTheaterGazePacket(active_.shmPtr, pkt);
    syncTheaterCompositorLease(nowMs, paths, samp.overlayVisible);

    // Persist a 1 Hz on-head diagnostic snapshot ONLY while valid on-head (never overwritten during standby)
    // so live eye NDC, world ray, and screen basis remain inspectable after taking the headset off.
    if (samp.gazeValid && samp.poseValid && samp.overlayVisible && samp.mappingValid &&
        !active_.appDir.empty() && (nowMs - active_.lastDiagWriteMs) >= 1000.0) {
        active_.lastDiagWriteMs = nowMs;
        std::string diagPath = joinPath(active_.appDir,
                                        strfmt("gaze_diag_%llx.json", static_cast<unsigned long long>(active_.nonce)));
        std::string diagJson = strfmt(
            "{\n"
            "  \"schema\": 3,\n"
            "  \"appid\": %u,\n"
            "  \"nonce\": \"%llx\",\n"
            "  \"sample_mono_ns\": %llu,\n"
            "  \"sensor_seq\": %u,\n"
            "  \"independent_raw\": %s,\n"
            "  \"is_held\": %s,\n"
            "  \"eye_valid\": [%s, %s],\n"
            "  \"calib_epoch\": %u,\n"
            "  \"baseline_gen\": %u,\n"
            "  \"confidence_pct\": %u,\n"
            "  \"protection_margin_deg\": %.3f,\n"
            "  \"valve_discrepancy_deg\": %.3f,\n"
            "  \"usercal_solves\": %u,\n"
            "  \"usercal_click_rms_deg\": %.2f,\n"
            "  \"usercal_rot_l_deg\": [%.2f, %.2f, %.2f],\n"
            "  \"usercal_rot_r_deg\": [%.2f, %.2f, %.2f],\n"
            "  \"clean_rot_l_deg\": [%.2f, %.2f, %.2f],\n"
            "  \"clean_rot_r_deg\": [%.2f, %.2f, %.2f],\n"
            "  \"clean_gain\": [%.3f, %.3f],\n"
            "  \"overlay_key\": %s,\n"
            "  \"overlay_tex\": [%u, %u],\n"
            "  \"layer1_visible\": %s,\n"
            "  \"layer1_tex\": [%u, %u],\n"
            "  \"raw_left_ndc\": [%.5f, %.5f],\n"
            "  \"raw_right_ndc\": [%.5f, %.5f],\n"
            "  \"gaze_uv\": [%.5f, %.5f],\n"
            "  \"eye_origin\": [%.4f, %.4f, %.4f],\n"
            "  \"gaze_dir\": [%.5f, %.5f, %.5f],\n"
            "  \"screen_origin\": [%.4f, %.4f, %.4f],\n"
            "  \"screen_axis_u\": [%.4f, %.4f, %.4f],\n"
            "  \"screen_axis_v\": [%.4f, %.4f, %.4f]\n"
            "}\n",
            active_.appid,
            static_cast<unsigned long long>(active_.nonce),
            static_cast<unsigned long long>(obsNs),
            samp.sensorSeq,
            samp.independentRaw ? "true" : "false",
            samp.isHeld ? "true" : "false",
            samp.eyeValid[0] ? "true" : "false",
            samp.eyeValid[1] ? "true" : "false",
            samp.calibEpoch,
            samp.baselineGen,
            static_cast<unsigned>(samp.confidencePct),
            static_cast<double>(marginDeg),
            static_cast<double>(samp.valveDiscrepancyDeg),
            samp.usercalSolves,
            static_cast<double>(samp.usercalClickRmsDeg),
            static_cast<double>(samp.usercalRotL[0]), static_cast<double>(samp.usercalRotL[1]), static_cast<double>(samp.usercalRotL[2]),
            static_cast<double>(samp.usercalRotR[0]), static_cast<double>(samp.usercalRotR[1]), static_cast<double>(samp.usercalRotR[2]),
            static_cast<double>(samp.cleanRotL[0]), static_cast<double>(samp.cleanRotL[1]), static_cast<double>(samp.cleanRotL[2]),
            static_cast<double>(samp.cleanRotR[0]), static_cast<double>(samp.cleanRotR[1]), static_cast<double>(samp.cleanRotR[2]),
            static_cast<double>(samp.cleanGain[0]), static_cast<double>(samp.cleanGain[1]),
            jsonEscape(samp.overlayKey).c_str(),
            samp.overlayTexW, samp.overlayTexH,
            samp.layer1Visible ? "true" : "false",
            samp.layer1TexW, samp.layer1TexH,
            static_cast<double>(samp.rawLeftNdc[0]), static_cast<double>(samp.rawLeftNdc[1]),
            static_cast<double>(samp.rawRightNdc[0]), static_cast<double>(samp.rawRightNdc[1]),
            static_cast<double>(pkt.gazeUV[0]), static_cast<double>(pkt.gazeUV[1]),
            static_cast<double>(pkt.eyeOrigin[0]), static_cast<double>(pkt.eyeOrigin[1]), static_cast<double>(pkt.eyeOrigin[2]),
            static_cast<double>(pkt.gazeDirection[0]), static_cast<double>(pkt.gazeDirection[1]), static_cast<double>(pkt.gazeDirection[2]),
            static_cast<double>(pkt.screenOrigin[0]), static_cast<double>(pkt.screenOrigin[1]), static_cast<double>(pkt.screenOrigin[2]),
            static_cast<double>(pkt.screenAxisU[0]), static_cast<double>(pkt.screenAxisU[1]), static_cast<double>(pkt.screenAxisU[2]),
            static_cast<double>(pkt.screenAxisV[0]), static_cast<double>(pkt.screenAxisV[1]), static_cast<double>(pkt.screenAxisV[2]));
        writeFileAtomic(diagPath, diagJson, 0644);
    }
}

void FlatSessionManager::tick(double nowMs, const HudPaths& paths, const ProfilesDb& db, SteamVrBridge* vr) {
    lastPaths_ = paths;
    hasLastPaths_ = true;
    // Never publish theater foveation while a real SteamVR Scene VR game is running!
    if (vr && vr->connected() && vr->activeSceneAppId() != 0u) {
        if (active_.valid) closeActive();
        return;
    }

    if ((nowMs - lastDiscoveryMs_) >= 250.0) {
        lastDiscoveryMs_ = nowMs;
        discoverActiveSession(paths, db, vr);
    }
    if (!active_.valid) return;

    if ((nowMs - lastCfgReloadMs_) >= 200.0) {
        lastCfgReloadMs_ = nowMs;
        SfFlatConfig latest = readFlatLiveConfig(paths, active_.appid);
        if (latest.enabled != active_.cfg.enabled || latest.mode != active_.cfg.mode ||
            latest.eyetrack != active_.cfg.eyetrack || latest.maxFragment != active_.cfg.maxFragment ||
            latest.upscale != active_.cfg.upscale || latest.sharpTier != active_.cfg.sharpTier ||
            latest.upscaleFxaa != active_.cfg.upscaleFxaa || latest.debug != active_.cfg.debug ||
            std::fabs(latest.foveaDeg - active_.cfg.foveaDeg) > 0.05f ||
            std::fabs(latest.midDeg - active_.cfg.midDeg) > 0.05f) {
            active_.cfg = latest;
            active_.cfgGen++;
        }
    }

    // 250 Hz (~3.5 ms) gaze broker cadence keeps broker sampling lag under 2 ms average
    if ((nowMs - lastGazePublishMs_) >= 3.3) {
        lastGazePublishMs_ = nowMs;
        publishGazeTick(nowMs, paths, vr);
    }
}

}  // namespace sfhud
