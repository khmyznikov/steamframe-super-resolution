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
        "debug=%d\n",
        c.version,
        c.enabled ? 1 : 0,
        sfFlatModeName(c.mode),
        c.eyetrack ? 1 : 0,
        static_cast<double>(c.foveaDeg),
        static_cast<double>(c.midDeg),
        c.maxFragment >= 4u ? 4u : 2u,
        c.debug ? 1 : 0);
}

SfFlatConfig readFlatLiveConfig(const HudPaths& paths, uint32_t appid) {
    SfFlatConfig cfg{};
    cfg.enabled = true;
    cfg.mode = SF_FLAT_MODE_THEATER_VRS;
    cfg.eyetrack = true;
    cfg.foveaDeg = 15.0f;
    cfg.midDeg = 28.0f;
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
    const Json& ri = j.get("rate_image");
    if (ri.size() >= 2) {
        out.rateW = static_cast<uint32_t>(ri.at(0).asNumber(0));
        out.rateH = static_cast<uint32_t>(ri.at(1).asNumber(0));
    }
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

void FlatSessionManager::revokeApp(const HudPaths& paths, uint32_t appid) {
    if (active_.valid && active_.appid == appid) {
        closeActive();
    }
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
        }
    }
}

void FlatSessionManager::discoverActiveSession(const HudPaths& paths, const ProfilesDb& db) {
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
                    active_.mapGen++;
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
            return;
        }
    }
}

void FlatSessionManager::publishGazeTick(SteamVrBridge* vr) {
    if (!active_.valid || !active_.shmPtr) return;

    TheaterOverlaySample samp{};
    if (vr && vr->connected()) {
        vr->sampleTheaterOverlay(active_.appid, samp);
    }
    lastSample_ = samp;

    SfTheaterGazePacket pkt{};
    pkt.magic = kSfTheaterGazeMagic;
    pkt.version = kSfTheaterGazeVersion;
    pkt.size = kSfTheaterGazeSize;
    pkt.sessionNonce = active_.nonce;
    pkt.sampleMonoNs = monoNowNs();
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

    // Add 1.5-deg tracking/saccade guard margin to fovea and mid-ring half-angles (Astra 6.7)
    pkt.cosFovea = sfCosDegClamped(active_.cfg.foveaDeg + 1.5f);
    pkt.cosMid = sfCosDegClamped(active_.cfg.midDeg + 1.5f);

    sfWriteTheaterGazePacket(active_.shmPtr, pkt);
}

void FlatSessionManager::tick(double nowMs, const HudPaths& paths, const ProfilesDb& db, SteamVrBridge* vr) {
    // Never publish theater foveation while a real SteamVR Scene VR game is running!
    if (vr && vr->connected() && vr->activeSceneAppId() != 0u) {
        if (active_.valid) closeActive();
        return;
    }

    if ((nowMs - lastDiscoveryMs_) >= 250.0) {
        lastDiscoveryMs_ = nowMs;
        discoverActiveSession(paths, db);
    }
    if (!active_.valid) return;

    if ((nowMs - lastCfgReloadMs_) >= 200.0) {
        lastCfgReloadMs_ = nowMs;
        SfFlatConfig latest = readFlatLiveConfig(paths, active_.appid);
        if (latest.enabled != active_.cfg.enabled || latest.mode != active_.cfg.mode ||
            latest.eyetrack != active_.cfg.eyetrack || latest.maxFragment != active_.cfg.maxFragment ||
            std::fabs(latest.foveaDeg - active_.cfg.foveaDeg) > 0.05f ||
            std::fabs(latest.midDeg - active_.cfg.midDeg) > 0.05f) {
            active_.cfg = latest;
            active_.cfgGen++;
        }
    }

    if ((nowMs - lastGazePublishMs_) >= 9.5) {
        lastGazePublishMs_ = nowMs;
        publishGazeTick(vr);
    }
}

}  // namespace sfhud
