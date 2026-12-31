// Phase 1 Unit & Freestanding Conformance Suite for vr/core/{flat_vrs,theater_geometry,theater_session,flat_config}.h
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "core/config_schema.h"
#include "core/flat_config.h"
#include "core/flat_vrs.h"
#include "core/gaze_filter.h"
#include "core/theater_geometry.h"
#include "core/theater_session.h"
#include "core/trusted_gaze.h"
#include "core/vr_scene_vrs.h"
#include "openvr_min.h"
#include "sf_vr_shared_gaze.h"

static int gFails = 0;
#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            ++gFails;                                                                    \
        }                                                                                \
    } while (0)

int main() {
    // 1. Rate encoding & partial tile dimensions
    CHECK(sfFlatVrsEncodeRate(1, 1) == 0x00u);
    CHECK(sfFlatVrsEncodeRate(1, 2) == 0x01u);
    CHECK(sfFlatVrsEncodeRate(2, 1) == 0x04u);
    CHECK(sfFlatVrsEncodeRate(2, 2) == 0x05u);
    CHECK(sfFlatVrsEncodeRate(4, 4) == 0x0Au);

    uint32_t rw = 0, rh = 0;
    sfFlatVrsRateExtent(1920, 1080, rw, rh);
    CHECK(rw == 240u && rh == 135u);
    sfFlatVrsRateExtent(1600, 900, rw, rh);
    CHECK(rw == 200u && rh == 113u);  // partial bottom tile row (900 -> 113 * 8 = 904)

    // 2. Asymmetric Steam Frame projection unprojection (using real Steam Frame P00/P11/P02/P12!)
    float dEye[3] = {};
    CHECK(sfUnprojectOpenVrEyeRay(0.0f, 0.0f, 0.6962f, 0.6896f, -0.1482f, -0.1908f, dEye));
    CHECK(dEye[2] < -0.90f);
    float expectedTx = -0.1482f / 0.6962f;
    float expectedTy = -0.1908f / 0.6896f;
    CHECK(std::fabs((dEye[0] / -dEye[2]) - expectedTx) < 1e-4f);
    CHECK(std::fabs((dEye[1] / -dEye[2]) - expectedTy) < 1e-4f);

    // Reject garbage / NaN projection
    CHECK(!sfUnprojectOpenVrEyeRay(0.0f, 0.0f, 0.0f, 0.69f, 0.0f, 0.0f, dEye));
    CHECK(!sfUnprojectOpenVrEyeRay(5.0f, 0.0f, 0.69f, 0.69f, 0.0f, 0.0f, dEye));

    // 3. Eye-to-head + HMD-to-world ray transform + SE(3) rigidity check
    const float hmdM[3][4] = {{1, 0, 0, 0.1f}, {0, 1, 0, 1.5f}, {0, 0, 1, 0.2f}};
    const float eyeM[3][4] = {{1, 0, 0, -0.0315f}, {0, 1, 0, 0.0f}, {0, 0, 1, 0.0f}};
    float wOrig[3] = {}, wDir[3] = {};
    const float fwd[3] = {0.0f, 0.0f, -1.0f};
    CHECK(sfTransformEyeRayToWorld(hmdM, eyeM, fwd, wOrig, wDir));
    CHECK(std::fabs(wOrig[0] - (0.1f - 0.0315f)) < 1e-5f);
    CHECK(std::fabs(wOrig[1] - 1.5f) < 1e-5f);
    CHECK(std::fabs(wOrig[2] - 0.2f) < 1e-5f);
    CHECK(std::fabs(wDir[2] - (-1.0f)) < 1e-5f);

    const float badHmdM[3][4] = {{0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}};
    CHECK(!sfTransformEyeRayToWorld(badHmdM, eyeM, fwd, wOrig, wDir));

    // 4. Overlay UV -> Vulkan UV (bottom-left -> top-left) + anchored basis exact hit precision
    float ug = 0.0f, vg = 0.0f;
    sfOverlayUvToVulkanUv(0.25f, 0.80f, ug, vg);
    CHECK(std::fabs(ug - 0.25f) < 1e-6f && std::fabs(vg - 0.20f) < 1e-6f);

    // 85-deg wide 16:9 giant virtual TV: width=3.66m, height=2.06m at distance 2.0m
    const float hitPt[3] = {0.5f, 1.3f, -2.0f};
    const float rightU[3] = {1.0f, 0.0f, 0.0f};
    const float upU[3] = {0.0f, 1.0f, 0.0f};
    float scrO[3] = {}, axU[3] = {}, axV[3] = {};
    CHECK(sfBuildAnchoredScreenBasis(hitPt, 0.65f, 0.30f, rightU, 3.66f, upU, 2.06f, scrO, axU, axV));

    // Verify P(0.65, 0.30) == hitPt to machine precision!
    float recX = scrO[0] + 0.65f * axU[0] + 0.30f * axV[0];
    float recY = scrO[1] + 0.65f * axU[1] + 0.30f * axV[1];
    float recZ = scrO[2] + 0.65f * axU[2] + 0.30f * axV[2];
    CHECK(std::fabs(recX - hitPt[0]) < 1e-5f);
    CHECK(std::fabs(recY - hitPt[1]) < 1e-5f);
    CHECK(std::fabs(recZ - hitPt[2]) < 1e-5f);

    // 4b. Verify 2x2 ComputeOverlayIntersection Jacobian recovers exact scaled world dimensions
    //     under SteamVR DashboardScale = 3.2x (8.54m x 4.81m @ z=-4.66m, where GetOverlayWidthInMeters stays 2.67m!)
    {
        const float trueW = 2.67f * 3.2f;   // 8.544m
        const float trueH = 1.50f * 3.2f;   // 4.800m
        const float orig[3] = {-0.5f * trueW, 2.14f + 0.5f * trueH, -4.66f};
        auto evalScreen = [&](float u, float v, float p[3]) {
            p[0] = orig[0] + u * trueW;
            p[1] = orig[1] - v * trueH;
            p[2] = orig[2];
        };
        float p0[3], p1[3], p2[3], jO[3], jU[3], jV[3];
        evalScreen(0.42f, 0.58f, p0);
        evalScreen(0.431f, 0.5805f, p1);
        evalScreen(0.4195f, 0.568f, p2);
        CHECK(sfBuildJacobianScreenBasis(p0, 0.42f, 0.58f, p1, 0.431f, 0.5805f, p2, 0.4195f, 0.568f, jO, jU, jV));
        CHECK(std::fabs(jU[0] - trueW) < 1e-3f);
        CHECK(std::fabs(jV[1] - (-trueH)) < 1e-3f);
        CHECK(std::fabs(jO[0] - orig[0]) < 1e-3f);
        CHECK(std::fabs(jO[1] - orig[1]) < 1e-3f);
    }

    // 5. Angular VRS map generation: verify 85-deg TV (~12% 1x1) vs 35-deg small window (>65% 1x1)
    std::vector<uint8_t> map(240 * 135, 0xFF);
    const float eye0[3] = {0.0f, 1.2f, 0.0f};
    const float centerHit[3] = {0.0f, 1.2f, -2.0f};
    const float centerDir[3] = {0.0f, 0.0f, -1.0f};
    const float fullRect[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    float cos15 = sfCosDegClamped(15.0f);
    float cos28 = sfCosDegClamped(28.0f);
    CHECK(std::fabs(cos15 - std::cos(15.0 * 3.141592653589793 / 180.0)) < 1e-5f);

    CHECK(sfBuildAnchoredScreenBasis(centerHit, 0.5f, 0.5f, rightU, 3.66f, upU, 2.06f, scrO, axU, axV));
    SfFlatVrsMapStats stBig{};
    sfFlatVrsGenerateAngularMap(map.data(), 1920, 1080, eye0, centerDir, scrO, axU, axV,
                                cos15, cos28, fullRect, 4u, true, &stBig);
    float covBig1x1 = float(stBig.tiles1x1) / float(stBig.totalTiles);
    CHECK(covBig1x1 > 0.09f && covBig1x1 < 0.16f);
    CHECK(stBig.tiles2x2 > 0u && stBig.tiles4x4 > 0u);
    CHECK(map[67 * 240 + 120] == kSfFlatVrsRate1x1);  // center is 1x1
    CHECK(map[0] == kSfFlatVrsRate4x4);               // extreme corner is 4x4

    // Small 35-deg window at 2.0m (width = 1.26m, height = 0.71m): fovea covers majority of window!
    CHECK(sfBuildAnchoredScreenBasis(centerHit, 0.5f, 0.5f, rightU, 1.26f, upU, 0.71f, scrO, axU, axV));
    SfFlatVrsMapStats stSmall{};
    sfFlatVrsGenerateAngularMap(map.data(), 1920, 1080, eye0, centerDir, scrO, axU, axV,
                                cos15, cos28, fullRect, 2u, false, &stSmall);
    float covSmall1x1 = float(stSmall.tiles1x1) / float(stSmall.totalTiles);
    CHECK(covSmall1x1 > 0.65f);
    CHECK(stSmall.tiles4x4 == 0u);

    // 6. Seqlock packet write/read + TTL / mismatch / off-screen validation
    SfTheaterGazePacket shm{};
    SfTheaterGazePacket pkt{};
    pkt.magic = kSfTheaterGazeMagic;
    pkt.version = kSfTheaterGazeVersion;
    pkt.size = kSfTheaterGazeSize;
    pkt.sessionNonce = 0x1122334455667788ULL;
    pkt.sampleMonoNs = 1000000000ULL;
    pkt.appid = 1544360u;
    pkt.flags = kSfTheaterRequiredActiveFlags;
    pkt.renderWidth = 1920u;
    pkt.renderHeight = 1080u;
    pkt.swapchainGeneration = 3ULL;
    pkt.gazeUV[0] = 0.5f; pkt.gazeUV[1] = 0.5f;
    pkt.eyeOrigin[0] = 0.0f; pkt.eyeOrigin[1] = 1.2f; pkt.eyeOrigin[2] = 0.0f;
    pkt.gazeDirection[0] = 0.0f; pkt.gazeDirection[1] = 0.0f; pkt.gazeDirection[2] = -1.0f;
    std::memcpy(pkt.screenOrigin, scrO, sizeof(scrO));
    std::memcpy(pkt.screenAxisU, axU, sizeof(axU));
    std::memcpy(pkt.screenAxisV, axV, sizeof(axV));
    pkt.cosFovea = cos15;
    pkt.cosMid = cos28;
    pkt.contentRect[0] = 0.0f; pkt.contentRect[1] = 0.0f;
    pkt.contentRect[2] = 1.0f; pkt.contentRect[3] = 1.0f;
    pkt.maxFragmentSize = 2u;

    sfWriteTheaterGazePacket(&shm, pkt);
    CHECK((shm.sequence & 1ULL) == 0ULL && shm.sequence == 2ULL);
    SfTheaterGazePacket snap{};
    CHECK(sfReadTheaterGazePacket(&shm, snap));
    CHECK(sfValidateTheaterGazePacket(snap, 0x1122334455667788ULL, 1544360u, 1920u, 1080u, 3ULL, 1015000000ULL));
    // Stale (> 40 ms) must reject!
    CHECK(!sfValidateTheaterGazePacket(snap, 0x1122334455667788ULL, 1544360u, 1920u, 1080u, 3ULL, 1050000000ULL));
    // Wrong nonce / appid / swapchainGen must reject!
    CHECK(!sfValidateTheaterGazePacket(snap, 0x99ULL, 1544360u, 1920u, 1080u, 3ULL, 1015000000ULL));
    CHECK(!sfValidateTheaterGazePacket(snap, 0x1122334455667788ULL, 999u, 1920u, 1080u, 3ULL, 1015000000ULL));
    CHECK(!sfValidateTheaterGazePacket(snap, 0x1122334455667788ULL, 1544360u, 1920u, 1080u, 4ULL, 1015000000ULL));
    // Off-screen gaze UV (looking past TV bezel, e.g. u=1.45) MUST stay valid and yield 0% 1x1!
    snap.gazeUV[0] = 1.45f; snap.gazeUV[1] = 0.50f;
    CHECK(sfValidateTheaterGazePacket(snap, 0x1122334455667788ULL, 1544360u, 1920u, 1080u, 3ULL, 1015000000ULL));
    {
        float offDir[3] = {1.0f, 0.0f, -0.4f}; // ~68 deg off to the right of TV
        sfNormalize3(offDir);
        SfFlatVrsMapStats stOff{}, stCoarse{};
        sfFlatVrsGenerateAngularMap(map.data(), 1920, 1080, eye0, offDir, scrO, axU, axV,
                                    cos15, cos28, fullRect, 4u, true, &stOff);
        CHECK(stOff.tiles1x1 == 0u && stOff.tiles4x4 == stOff.totalTiles);
        sfFlatVrsFillCoarse(map.data(), stOff.totalTiles, 2u, true, &stCoarse);
        CHECK(stCoarse.tiles1x1 == 0u && stCoarse.tiles2x2 == stOff.totalTiles && stCoarse.tiles4x4 == 0u);
    }

    // 7. Flat config INI parser (including fps_limit=0/30..120 clamping)
    const char* ini = "version=1\nenabled=1\nmode=theater_vrs\neyetrack=1\nfovea_deg=16.5\nmid_deg=30\nmax_fragment=4\nfps_limit=60\ndebug=1\n";
    SfFlatConfig cfg{};
    sfParseFlatConfigIni(ini, std::strlen(ini), cfg);
    CHECK(cfg.enabled && cfg.mode == SF_FLAT_MODE_THEATER_VRS && cfg.eyetrack && cfg.debug);
    CHECK(std::fabs(cfg.foveaDeg - 16.5f) < 1e-4f && std::fabs(cfg.midDeg - 30.0f) < 1e-4f &&
          cfg.maxFragment == 4u && cfg.fpsLimit == 60u);
    {
        SfFlatConfig cLow{}, cOff{};
        const char* iniLow = "fps_limit=5\n";
        const char* iniOff = "fps_limit=0\n";
        sfParseFlatConfigIni(iniLow, std::strlen(iniLow), cLow);
        sfParseFlatConfigIni(iniOff, std::strlen(iniOff), cOff);
        CHECK(cLow.fpsLimit == 15u);
        CHECK(cOff.fpsLimit == 0u);
    }

    // 8. Tear-free PROT_READ `/dev/shm/eye-server.mmap` protocol + Usercal-poisoning invariance + Observability gates
    {
        auto writeSyntheticEyeMmap = [](std::vector<uint8_t>& buf, int32_t lockVal, uint32_t seqVal,
                                        double tsSec, const float rawL[3], const float rawR[3],
                                        const float calL[3], const float calR[3],
                                        float wL = 0.96f, float wR = 0.96f) {
            if (buf.size() < 0x300u) buf.assign(0x300u, 0u);
            std::memcpy(buf.data() + kSfEyeServerOffS2CMutexLock, &lockVal, 4);
            std::memcpy(buf.data() + kSfEyeServerOffS2CSeq, &seqVal, 4);
            uint8_t* p = buf.data() + kSfEyeServerOffS2CPayload;
            uint32_t ver = 1u;
            std::memcpy(p + 0u, &ver, 4);
            p[4] = 0u; // Verify reader NEVER gates on byte +4 (which is 0 on live hardware!)
            std::memcpy(p + 5u, &tsSec, 8);
            std::memcpy(p + 13u, calL, 12);
            std::memcpy(p + 25u, calR, 12);
            std::memcpy(p + 73u, rawL, 12);
            std::memcpy(p + 85u, rawR, 12);
            const float dirVarL[3] = {0.000522f, 0.001333f, 0.000409f};
            const float dirVarR[3] = {0.000627f, 0.001721f, 0.000484f};
            std::memcpy(p + 97u, dirVarL, 12);
            std::memcpy(p + 109u, dirVarR, 12);
            std::memcpy(p + 121u, &wL, 4);
            std::memcpy(p + 125u, &wR, 4);
            float var = 0.000044f;
            for (int i = 0; i < 4; ++i) std::memcpy(p + 145u + i * 4u, &var, 4);
        };

        std::vector<uint8_t> mmapBuf(0x300u, 0u);
        // Realistic factory-calibrated pre-Usercal CDSP rays at 3.10 m screen (+0.010 rad vergence, ~0.9 deg residual)
        float rawL[3] = {+0.014f, +0.012f, -1.0f};
        float rawR[3] = {-0.008f, -0.012f, -1.0f};
        float calCleanL[3] = {+0.010f, 0.0f, -1.0f};
        float calCleanR[3] = {-0.010f, 0.0f, -1.0f};
        sfNormalize3(rawL); sfNormalize3(rawR);
        sfNormalize3(calCleanL); sfNormalize3(calCleanR);

        // 8a. Reject locked mutex, seq==0, and stale (>180 ms) HMD-off timestamps; accept valid unlocked snapshot & S2C+97/+109 variance!
        writeSyntheticEyeMmap(mmapBuf, /*lock=*/2504, /*seq=*/10u, 100.0, rawL, rawR, calCleanL, calCleanR);
        SfRawEyeServerSample rawOut{};
        CHECK(!sfReadEyeServerMmapSnapshot(mmapBuf.data(), mmapBuf.size(), 100005000000ULL, rawOut));
        writeSyntheticEyeMmap(mmapBuf, /*lock=*/0, /*seq=*/0u, 100.0, rawL, rawR, calCleanL, calCleanR);
        CHECK(!sfReadEyeServerMmapSnapshot(mmapBuf.data(), mmapBuf.size(), 100005000000ULL, rawOut));
        writeSyntheticEyeMmap(mmapBuf, /*lock=*/0, /*seq=*/10u, 100.0, rawL, rawR, calCleanL, calCleanR);
        CHECK(sfReadEyeServerMmapSnapshot(mmapBuf.data(), mmapBuf.size(), 100006000000ULL, rawOut));  // 6 ms age -> fresh!
        CHECK(sfReadEyeServerMmapSnapshot(mmapBuf.data(), mmapBuf.size(), 100083000000ULL, rawOut));  // 83 ms 15 Hz Theater peak age -> fresh!
        CHECK(!sfReadEyeServerMmapSnapshot(mmapBuf.data(), mmapBuf.size(), 100220000000ULL, rawOut)); // 220 ms HMD-off age -> stale!
        CHECK(std::fabs(rawOut.sigmaRad[0] - std::sqrt(0.5f * (0.000522f + 0.001333f + 0.000409f))) < 1e-5f);
        CHECK(std::fabs(rawOut.sigmaRad[1] - std::sqrt(0.5f * (0.000627f + 0.001721f + 0.000484f))) < 1e-5f);

        // 8b. Exact Rodrigues + XY gain `ApplyUsercal` poisoning on BOTH S2C+13/+25 AND S2C+73/+85 + real headset captures!
        // Poison BOTH channels using the exact runaway Usercal recorded on-head (`L (-13.40, -14.42, -5.14) k=1.034`,
        // `R (-11.13, -19.92, +0.76) k=0.995`), then recover via `sfUndoValveUsercal`!
        const SfValveEyeUsercal poisonUcalL{{-13.40f, -14.42f, -5.14f}, 1.034f};
        const SfValveEyeUsercal poisonUcalR{{-11.13f, -19.92f, +0.76f}, 0.995f};
        float postRawL[3]{}, postRawR[3]{}, postCalL[3]{}, postCalR[3]{};
        CHECK(sfApplyValveUsercal(rawL, poisonUcalL, postRawL));
        CHECK(sfApplyValveUsercal(rawR, poisonUcalR, postRawR));
        CHECK(sfApplyValveUsercal(calCleanL, poisonUcalL, postCalL));
        CHECK(sfApplyValveUsercal(calCleanR, poisonUcalR, postCalR));

        const float idPose[3][4] = {{1, 0, 0, 0}, {0, 1, 0, 1.5f}, {0, 0, 1, 0}};
        SfPassiveEyeCalibrator calA{}, calB{};
        CHECK(calA.calibEpoch == 1u);
        for (uint32_t f = 0; f < 80u; ++f) {
            double t = 100.010 + 0.010 * static_cast<double>(f);
            uint64_t nowSimNs = static_cast<uint64_t>((t + 0.005) * 1e9);
            SfRawEyeServerSample sClean{}, sPoison{};
            writeSyntheticEyeMmap(mmapBuf, 0, 11u + f, t, rawL, rawR, calCleanL, calCleanR);
            CHECK(sfReadEyeServerMmapSnapshot(mmapBuf.data(), mmapBuf.size(), nowSimNs, sClean));
            writeSyntheticEyeMmap(mmapBuf, 0, 11u + f, t, postRawL, postRawR, postCalL, postCalR);
            CHECK(sfReadEyeServerMmapSnapshot(mmapBuf.data(), mmapBuf.size(), nowSimNs, sPoison));
            CHECK(sfUndoValveUsercal(sPoison.rawDir[0], poisonUcalL, sPoison.rawDir[0]));
            CHECK(sfUndoValveUsercal(sPoison.rawDir[1], poisonUcalR, sPoison.rawDir[1]));
            calA.ingestSample(sClean, idPose, 0.063f, 3.10f, 0.001f);
            calB.ingestSample(sPoison, idPose, 0.063f, 3.10f, 0.001f);
        }
        float unpoisonL[3]{}, unpoisonR[3]{};
        CHECK(sfUndoValveUsercal(postRawL, poisonUcalL, unpoisonL));
        CHECK(sfUndoValveUsercal(postRawR, poisonUcalR, unpoisonR));
        float qA0[3]{}, qB0[3]{}, qA1[3]{}, qB1[3]{};
        calA.transformEyeRay(0, rawL, qA0);
        calB.transformEyeRay(0, unpoisonL, qB0);
        calA.transformEyeRay(1, rawR, qA1);
        calB.transformEyeRay(1, unpoisonR, qB1);
        // Zero sensitivity to Valve's poisoned Usercal (< 1e-5 rad == 0.0005 deg!)
        for (int k = 0; k < 3; ++k) {
            CHECK(std::fabs(qA0[k] - qB0[k]) < 1e-5f);
            CHECK(std::fabs(qA1[k] - qB1[k]) < 1e-5f);
        }
        // Verify smooth differential convergence canceled vertical disparity & converged horizontally at 3.10 m!
        CHECK(std::fabs(qA0[1] - qA1[1]) < 4e-3f);
        CHECK(std::fabs((qA0[0] / -qA0[2]) - (+0.0315f / 3.10f)) < 4e-3f);
        CHECK(std::fabs((qA1[0] / -qA1[2]) - (-0.0315f / 3.10f)) < 4e-3f);

        // Replay real captured Steam Frame poisoned frames (2026-12-28 15:15:22 seq=8374 & 15:17:32 seq=10332):
        {
            // Frame 8374: raw post-Usercal had impossible -4.1 deg divergent wall-eyed vergence (+0.2809 vs +0.3474)!
            const float cap8374L[3] = {+0.28088f, -0.16211f, -0.94524f};
            const float cap8374R[3] = {+0.34740f, -0.15092f, -0.92425f};
            const SfValveEyeUsercal u8374L{{-12.96f, -14.20f, -5.26f}, 1.055f};
            const SfValveEyeUsercal u8374R{{-11.64f, -20.31f, +0.46f}, 0.972f};
            float rec8374L[3]{}, rec8374R[3]{};
            CHECK(sfUndoValveUsercal(cap8374L, u8374L, rec8374L));
            CHECK(sfUndoValveUsercal(cap8374R, u8374R, rec8374R));
            CHECK(rec8374L[0] > rec8374R[0]); // Physiological convergent vergence (+1.0 deg) restored!
            CHECK(std::fabs(0.5f * (rec8374L[0] + rec8374R[0])) < 0.035f); // Rightward +18.6 deg shift eliminated!
            CHECK(0.5f * (rec8374L[1] + rec8374R[1]) > 0.02f);             // Downward -9.0 deg shift eliminated!

            // Frame 10332: verify second live capture recovery as well
            const float cap10332L[3] = {+0.327993f, -0.158268f, -0.930114f};
            const float cap10332R[3] = {+0.297407f, -0.170509f, -0.937897f};
            const SfValveEyeUsercal u10332L{{-12.86f, -11.87f, +2.24f}, 1.074f};
            const SfValveEyeUsercal u10332R{{-12.06f, -15.70f, +13.75f}, 0.928f};
            float rec10332L[3]{}, rec10332R[3]{};
            CHECK(sfUndoValveUsercal(cap10332L, u10332L, rec10332L));
            CHECK(sfUndoValveUsercal(cap10332R, u10332R, rec10332R));
            CHECK(rec10332L[0] > rec10332R[0]);
            CHECK(std::fabs(rec10332L[0] - 0.105f) < 0.005f && std::fabs(rec10332R[0] - 0.025f) < 0.005f);
        }

        // Verify continuous 15 Hz Dashboard visit (8.0 s gap, dSeq = 120) does NOT increment `calibEpoch`,
        // whereas a genuine 3.0 s HMD-off stall (dSeq = 1) DOES increment `calibEpoch`!
        {
            const uint32_t epochBeforeDash = calA.calibEpoch;
            SfRawEyeServerSample sAfterDash{};
            writeSyntheticEyeMmap(mmapBuf, 0, 90u + 120u, 108.800, rawL, rawR, calCleanL, calCleanR);
            CHECK(sfReadEyeServerMmapSnapshot(mmapBuf.data(), mmapBuf.size(), 108805000000ULL, sAfterDash));
            calA.ingestSample(sAfterDash, idPose, 0.063f, 3.10f, 0.001f);
            CHECK(calA.calibEpoch == epochBeforeDash);

            SfRawEyeServerSample sAfterHmdOff{};
            writeSyntheticEyeMmap(mmapBuf, 0, 211u, 112.000, rawL, rawR, calCleanL, calCleanR);
            CHECK(sfReadEyeServerMmapSnapshot(mmapBuf.data(), mmapBuf.size(), 112005000000ULL, sAfterHmdOff));
            calA.ingestSample(sAfterHmdOff, idPose, 0.063f, 3.10f, 0.001f);
            CHECK(calA.calibEpoch == epochBeforeDash + 1u);
        }

        // Also verify glancing at a close 0.40 m controller (`dRotX ~ +0.158 rad`) does NOT corrupt `alphaDiff`!
        const float alphaBeforeNear = calA.alphaDiff;
        float nearL[3] = {-0.22f, -0.30f, -1.0f};
        float nearR[3] = {-0.38f, -0.30f, -1.0f};
        sfNormalize3(nearL); sfNormalize3(nearR);
        SfRawEyeServerSample sNear{};
        writeSyntheticEyeMmap(mmapBuf, 0, 250u, 112.1, nearL, nearR, postCalL, postCalR);
        CHECK(sfReadEyeServerMmapSnapshot(mmapBuf.data(), mmapBuf.size(), 112105000000ULL, sNear));
        calA.ingestSample(sNear, idPose, 0.063f, 3.10f, 0.001f);
        CHECK(std::fabs(calA.alphaDiff - alphaBeforeNear) < 1e-6f);

        // 8c. Observability & Gauge-Invariance Proof (Astra Section 7):
        //   (i) Pure pitch VOR around X-axis at far depth commutes with common pitch `betaCommon`:
        //       Schur-complement Fisher gate MUST keep `x[1] == 0` (zero unobservable phantom drift!).
        const float trueAlpha = +2.6f * kSfDeg2Rad;
        const float trueBeta  = -3.4f * kSfDeg2Rad;
        auto synthRawForHeadPose = [&](const float hmdPose[3][4], const float targetWorld[3],
                                       uint32_t seq, double ts, SfRawEyeServerSample& outS) {
            // Compute true head-space direction to `targetWorld`
            const float vx = targetWorld[0] - hmdPose[0][3];
            const float vy = targetWorld[1] - hmdPose[1][3];
            const float vz = targetWorld[2] - hmdPose[2][3];
            // q_true = R_hmd^T * v / |v|
            float qTrue[3] = {
                hmdPose[0][0] * vx + hmdPose[1][0] * vy + hmdPose[2][0] * vz,
                hmdPose[0][1] * vx + hmdPose[1][1] * vy + hmdPose[2][1] * vz,
                hmdPose[0][2] * vx + hmdPose[1][2] * vy + hmdPose[2][2] * vz,
            };
            sfNormalize3(qTrue);
            // Invert R_y(-trueAlpha) * R_x(+trueBeta): u = R_x(-trueBeta) * R_y(+trueAlpha) * qTrue
            const float ca = std::cos(trueAlpha), sa = std::sin(trueAlpha);
            const float cb = std::cos(trueBeta),  sb = std::sin(trueBeta);
            const float vx1 =  ca * qTrue[0] + sa * qTrue[2];
            const float vy1 =  qTrue[1];
            const float vz1 = -sa * qTrue[0] + ca * qTrue[2];
            const float ux  =  vx1;
            const float uy  =  cb * vy1 + sb * vz1;
            const float uz  = -sb * vy1 + cb * vz1;
            const float zx  = ux / (-uz);
            const float zy  = uy / (-uz);
            // Add realistic factory CDSP residual (+0.008 rad horiz, +0.010 rad vert) + true vergence
            const float dist = std::sqrt(vx * vx + vy * vy + vz * vz);
            const float halfDisp = 0.5f * (0.063f / dist);
            float rL[3] = {zx + halfDisp + 0.008f, zy + 0.010f, -1.0f};
            float rR[3] = {zx - halfDisp - 0.008f, zy - 0.010f, -1.0f};
            sfNormalize3(rL); sfNormalize3(rR);
            outS = SfRawEyeServerSample{};
            outS.seq = seq;
            outS.sampleMonoNs = static_cast<uint64_t>(ts * 1e9);
            std::memcpy(outS.rawDir[0], rL, 12);
            std::memcpy(outS.rawDir[1], rR, 12);
            outS.dirVar[0][0] = 0.00010f; outS.dirVar[0][1] = 0.00010f; outS.dirVar[0][2] = 0.00008f;
            outS.dirVar[1][0] = 0.00010f; outS.dirVar[1][1] = 0.00010f; outS.dirVar[1][2] = 0.00008f;
            outS.validWeight[0] = outS.validWeight[1] = 0.98f;
            outS.sigmaRad[0] = outS.sigmaRad[1] = 0.012f;
        };

        SfPassiveEyeCalibrator calPitchOnly{};
        const float farTarget[3] = {0.0f, 1.5f, -500.0f};
        for (uint32_t i = 0; i < 20u; ++i) {
            float pitch = (-8.0f + 0.85f * static_cast<float>(i)) * kSfDeg2Rad;
            float cp = std::cos(pitch), sp = std::sin(pitch);
            float pose[3][4] = {{1, 0, 0, 0}, {0, cp, -sp, 1.5f}, {0, sp, cp, 0}};
            SfRawEyeServerSample s{};
            synthRawForHeadPose(pose, farTarget, i + 1u, 10.0 + 0.020 * i, s);
            calPitchOnly.ingestSample(s, pose, 0.063f, 0.0f, 0.001f);
        }
        // Under pure pitch around X at far distance, common pitch `x[1]` is gauge-unobservable -> strictly 0!
        CHECK(std::fabs(calPitchOnly.x[1]) < 1e-6f);

        //   (ii) Rich 3D head motion (combined yaw + roll + lateral/vertical translation on a 2.2 m target):
        //        Both `alphaCommon` and `betaCommon` become observable and converge toward `trueAlpha`, `trueBeta`,
        //        while `protectionMarginDeg()` shrinks as posterior covariance tightens!
        SfPassiveEyeCalibrator cal3D{};
        const float initialMargin = cal3D.protectionMarginDeg();
        const float nearTarget[3] = {0.10f, 1.55f, -2.20f};
        uint32_t seqCounter = 1u;
        double simT = 20.0;
        for (int win = 0; win < 6; ++win) {
            for (int i = 0; i < 20; ++i) {
                float ph = 0.31f * static_cast<float>(i) + 1.1f * static_cast<float>(win);
                float yaw   = 0.22f * std::sin(ph);
                float pitch = 0.16f * std::cos(0.8f * ph);
                float roll  = 0.26f * std::sin(1.3f * ph);
                float cy = std::cos(yaw),   sy = std::sin(yaw);
                float cp = std::cos(pitch), sp = std::sin(pitch);
                float cr = std::cos(roll),  sr = std::sin(roll);
                // R = R_y(yaw) * R_x(pitch) * R_z(roll)
                float pose[3][4] = {
                    {cy * cr + sy * sp * sr, -cy * sr + sy * sp * cr, sy * cp, 0.18f * std::sin(0.7f * ph)},
                    {cp * sr,                 cp * cr,               -sp,      1.50f + 0.14f * std::cos(0.9f * ph)},
                    {-sy * cr + cy * sp * sr, sy * sr + cy * sp * cr, cy * cp, 0.10f * std::sin(0.5f * ph)},
                };
                SfRawEyeServerSample s{};
                synthRawForHeadPose(pose, nearTarget, seqCounter++, simT, s);
                cal3D.ingestSample(s, pose, 0.063f, 2.20f, 0.001f);
                simT += 0.020;
            }
        }
        CHECK(cal3D.vorWindowsSolved >= 3u);
        CHECK(std::fabs(cal3D.x[0] - trueAlpha) < (0.85f * kSfDeg2Rad));
        CHECK(std::fabs(cal3D.x[1] - trueBeta)  < (0.85f * kSfDeg2Rad));
        CHECK(cal3D.protectionMarginDeg() < initialMargin);

        //   (iii) Monocular Right-eye-only (`wL = 0.12 < 0.55, wR = 1.00`) pure-pitch gauge invariance & 3D VOR convergence
        //         + re-wear `onFitChanged()` full residual reset + 15 Hz saturated `dirVar` decoupling!
        {
            const float headEyeOrig[2][3] = {{-0.0315f, 0.0f, 0.0f}, {+0.0315f, 0.0f, 0.0f}};
            SfPassiveEyeCalibrator calMonoPitch{};
            for (uint32_t i = 0; i < 20u; ++i) {
                float pitch = (-8.0f + 0.85f * static_cast<float>(i)) * kSfDeg2Rad;
                float cp = std::cos(pitch), sp = std::sin(pitch);
                float pose[3][4] = {{1, 0, 0, 0}, {0, cp, -sp, 1.5f}, {0, sp, cp, 0}};
                SfRawEyeServerSample s{};
                synthRawForHeadPose(pose, farTarget, i + 1u, 30.0 + 0.020 * i, s);
                s.validWeight[0] = 0.12f; // Left eye occluded (< 0.55)
                s.validWeight[1] = 1.00f;
                calMonoPitch.ingestSample(s, pose, 0.063f, 0.0f, 0.001f, true, headEyeOrig);
            }
            // Monocular pure pitch at far distance MUST keep unobservable common pitch `x[1] == 0`!
            CHECK(std::fabs(calMonoPitch.x[1]) < 1e-6f);

            // Monocular 3D rich head motion with saturated 15 Hz CDSP `dirVar` (`sigmaRad == 0.075 rad`)
            SfPassiveEyeCalibrator calMono3D{};
            const float initCalibMargin = calMono3D.calibAndTimingMarginDeg();
            uint32_t mSeq = 1u;
            double mT = 40.0;
            for (int win = 0; win < 8; ++win) {
                for (int i = 0; i < 20; ++i) {
                    float ph = 0.31f * static_cast<float>(i) + 1.1f * static_cast<float>(win);
                    float yaw   = 0.22f * std::sin(ph);
                    float pitch = 0.16f * std::cos(0.8f * ph);
                    float roll  = 0.26f * std::sin(1.3f * ph);
                    float cy = std::cos(yaw),   sy = std::sin(yaw);
                    float cp = std::cos(pitch), sp = std::sin(pitch);
                    float cr = std::cos(roll),  sr = std::sin(roll);
                    float pose[3][4] = {
                        {cy * cr + sy * sp * sr, -cy * sr + sy * sp * cr, sy * cp, 0.18f * std::sin(0.7f * ph)},
                        {cp * sr,                 cp * cr,               -sp,      1.50f + 0.14f * std::cos(0.9f * ph)},
                        {-sy * cr + cy * sp * sr, sy * sr + cy * sp * cr, cy * cp, 0.10f * std::sin(0.5f * ph)},
                    };
                    // Synthesize ray directly from Right eye world origin `T + R * oR`!
                    float oWorld[3] = {
                        pose[0][3] + pose[0][0] * headEyeOrig[1][0],
                        pose[1][3] + pose[1][0] * headEyeOrig[1][0],
                        pose[2][3] + pose[2][0] * headEyeOrig[1][0],
                    };
                    float vx = nearTarget[0] - oWorld[0], vy = nearTarget[1] - oWorld[1], vz = nearTarget[2] - oWorld[2];
                    float qTrue[3] = {
                        pose[0][0] * vx + pose[1][0] * vy + pose[2][0] * vz,
                        pose[0][1] * vx + pose[1][1] * vy + pose[2][1] * vz,
                        pose[0][2] * vx + pose[1][2] * vy + pose[2][2] * vz,
                    };
                    sfNormalize3(qTrue);
                    const float ca = std::cos(trueAlpha), sa = std::sin(trueAlpha);
                    const float cb = std::cos(trueBeta),  sb = std::sin(trueBeta);
                    const float vx1 =  ca * qTrue[0] + sa * qTrue[2];
                    const float vy1 =  qTrue[1];
                    const float vz1 = -sa * qTrue[0] + ca * qTrue[2];
                    const float ux  =  vx1;
                    const float uy  =  cb * vy1 + sb * vz1;
                    const float uz  = -sb * vy1 + cb * vz1;
                    float rR[3] = {ux / (-uz), uy / (-uz), -1.0f};
                    sfNormalize3(rR);

                    writeSyntheticEyeMmap(mmapBuf, 0, mSeq, mT, rR, rR, rR, rR, 0.12f, 1.00f);
                    // Inject live 15 Hz Steam Frame saturated `dirVar` (`0.0072, 0.0137, 0.0063`) at S2C+97/+109!
                    const float satVar[3] = {0.0072f, 0.0137f, 0.0063f};
                    std::memcpy(mmapBuf.data() + kSfEyeServerOffS2CPayload + 97u,  satVar, 12);
                    std::memcpy(mmapBuf.data() + kSfEyeServerOffS2CPayload + 109u, satVar, 12);

                    SfRawEyeServerSample sMono{};
                    CHECK(sfReadEyeServerMmapSnapshot(mmapBuf.data(), mmapBuf.size(), static_cast<uint64_t>((mT + 0.005) * 1e9), sMono));
                    // Raw `sigmaRad` contract preserved (`0.075f` clamp), while `calibAndTimingMarginDeg()` stays bounded!
                    CHECK(std::fabs(sMono.sigmaRad[1] - 0.075f) < 1e-6f);
                    // Verify `allowLearning=false` does NOT consume `lastLearnedSeq` before `allowLearning=true`!
                    if (i == 0) {
                        calMono3D.ingestSample(sMono, pose, 0.063f, 2.20f, 0.001f, /*allowLearning=*/false, headEyeOrig);
                    }
                    calMono3D.ingestSample(sMono, pose, 0.063f, 2.20f, 0.001f, /*allowLearning=*/true,  headEyeOrig);
                    ++mSeq;
                    mT += 0.020;
                }
            }
            CHECK(calMono3D.vorWindowsSolved >= 4u);
            CHECK(std::fabs(calMono3D.x[0] - trueAlpha) < (0.85f * kSfDeg2Rad));
            CHECK(std::fabs(calMono3D.x[1] - trueBeta)  < (0.85f * kSfDeg2Rad));
            CHECK(calMono3D.calibAndTimingMarginDeg() < initCalibMargin);
            CHECK(calMono3D.calibAndTimingMarginDeg() < 2.2f);

            // Physical HMD re-wear (`onFitChanged`) MUST clear residual `x` and `vorWindowsSolved`,
            // and `fromExplicitEvent=true` MUST coalesce with the subsequent HMD-off timestamp gap!
            const uint32_t epBefore = calMono3D.calibEpoch;
            calMono3D.onFitChanged(/*fromExplicitEvent=*/true);
            CHECK(calMono3D.calibEpoch == epBefore + 1u);
            CHECK(calMono3D.vorWindowsSolved == 0u);
            CHECK(std::fabs(calMono3D.x[0]) < 1e-6f && std::fabs(calMono3D.x[1]) < 1e-6f);
            SfRawEyeServerSample sPostGap{};
            synthRawForHeadPose(idPose, nearTarget, mSeq + 1u, mT + 4.0, sPostGap);
            calMono3D.ingestSample(sPostGap, idPose, 0.063f, 2.20f, 0.001f, true, headEyeOrig);
            CHECK(calMono3D.calibEpoch == epBefore + 1u); // Coalesced: no double-increment!
        }

        // 8d. SLERP pose history ring exact constant-angular-velocity check (90 deg @ t=0.25 == 22.5 deg!) & gap rejection
        SfPoseHistoryRing ring{};
        const float p0[3][4] = {{1, 0, 0, 0.0f}, {0, 1, 0, 1.0f}, {0, 0, 1, 0.0f}};
        const float a90 = 0.5f * kSfPi; // Full 90 deg yaw!
        const float p1[3][4] = {{std::cos(a90), 0, std::sin(a90), 0.4f}, {0, 1, 0, 1.2f}, {-std::sin(a90), 0, std::cos(a90), -0.2f}};
        ring.push(1000000000ULL, p0);
        ring.push(1010000000ULL, p1);
        float pQuarter[3][4]{};
        float skew = 1.0f;
        CHECK(ring.lookupAt(1002500000ULL, pQuarter, skew));
        CHECK(skew < 0.002f);
        CHECK(std::fabs(pQuarter[0][3] - 0.1f) < 1e-4f && std::fabs(pQuarter[1][3] - 1.05f) < 1e-4f);
        // At t=0.25 of 90 deg, angle MUST be 22.5 deg (sin(22.5 deg) = 0.382683), NOT 20.97 deg!
        CHECK(std::fabs(pQuarter[0][2] - std::sin(22.5f * kSfDeg2Rad)) < 2e-4f);
        // Missing-history gap >120 ms must reject interpolation cleanly
        const float p2[3][4] = {{1, 0, 0, 0.8f}, {0, 1, 0, 1.4f}, {0, 0, 1, 0.0f}};
        ring.push(1300000000ULL, p2);
        CHECK(!ring.lookupAt(1150000000ULL, pQuarter, skew));

        // Verify `sfProjectHeadPointToOpenVrNdc` is exact inverse of `sfUnprojectOpenVrEyeRay`
        const float eyeToHeadL[3][4] = {{1, 0, 0, -0.0315f}, {0, 1, 0, 0.0f}, {0, 0, 1, 0.0f}};
        const float inNdc[2] = {0.23f, -0.37f};
        float dUnproj[3]{};
        CHECK(sfUnprojectOpenVrEyeRay(inNdc[0], inNdc[1], 0.6962f, 0.6896f, -0.1482f, -0.1908f, dUnproj));
        const float headPt[3] = {eyeToHeadL[0][3] + dUnproj[0], eyeToHeadL[1][3] + dUnproj[1], eyeToHeadL[2][3] + dUnproj[2]};
        float outNdc[2]{};
        CHECK(sfProjectHeadPointToOpenVrNdc(headPt, eyeToHeadL, 0.6962f, 0.6896f, -0.1482f, -0.1908f, outNdc));
        CHECK(std::fabs(outNdc[0] - inNdc[0]) < 1e-5f && std::fabs(outNdc[1] - inNdc[1]) < 1e-5f);

        // 8e. SfStereoGazeFilter immediate invalidation & broker epoch snap
        SfStereoGazeFilter gf{};
        SfEyeGeometry eg[2]{};
        for (int e = 0; e < 2; ++e) {
            eg[e].tanL = -1.0f; eg[e].tanR = 1.0f; eg[e].tanD = -1.0f; eg[e].tanU = 1.0f;
            eg[e].R[0] = eg[e].R[4] = eg[e].R[8] = 1.0f;
            eg[e].valid = true;
        }
        const float g0[2] = {0.20f, 0.10f};
        gf.updateFrame(1, true, g0, g0, 0.0f, 0.0f, eg);
        CHECK(gf.active && gf.blinkHoldFrames == 18);
        gf.invalidateImmediate();
        CHECK(!gf.active && !gf.hwValid && gf.blinkHoldFrames == 0);
    }

    // 9. Stereo VR Scene VRS tile generation (Per-Eye, Side-by-Side Atlas, Multiview Union) & `scenevrs=` schema
    {
        SfLiveConfig lcfg{};
        sfParseLiveIniBuffer("scenevrs=2\n", lcfg, false, true);
        CHECK(lcfg.sceneVrs == 2 && (lcfg.seenMask & SF_SEEN_SCENEVRS) != 0u);
        sfParseLiveIniBuffer("scenevrs=99\n", lcfg, false, true);
        CHECK(lcfg.sceneVrs == 2);
        sfParseLiveIniBuffer("scenevrs=-3\n", lcfg, false, true);
        CHECK(lcfg.sceneVrs == 0);

        const uint32_t eyeW = 1728u, eyeH = 1728u;
        const uint32_t rtW = eyeW / 8u, rtH = eyeH / 8u;  // 216 x 216 tiles
        std::vector<uint8_t> mapL(rtW * rtH, 0xFFu);
        std::vector<uint8_t> mapR(rtW * rtH, 0xFFu);
        SfFlatVrsMapStats stL{}, stR{};
        sfVrSceneVrsGenerateEyeMap(mapL.data(), eyeW, eyeH, 0.25f, 0.50f, 0.20f, 0.36f, 4u, true, &stL);
        sfVrSceneVrsGenerateEyeMap(mapR.data(), eyeW, eyeH, 0.75f, 0.50f, 0.20f, 0.36f, 4u, true, &stR);
        CHECK(stL.tiles1x1 > 0u && stL.tiles2x2 > 0u && stL.tiles4x4 > 0u);
        CHECK(stL.tiles1x1 == stR.tiles1x1 && stL.tiles4x4 == stR.tiles4x4);
        CHECK(mapL[108u * rtW + 54u] == 0x00u);   // Left gaze (0.25, 0.50) -> 1x1
        CHECK(mapL[108u * rtW + 162u] == 0x0Au);  // Left periphery (0.75, 0.50) -> 4x4
        CHECK(mapR[108u * rtW + 162u] == 0x00u);  // Right gaze (0.75, 0.50) -> 1x1
        CHECK(mapR[108u * rtW + 54u] == 0x0Au);   // Right periphery (0.25, 0.50) -> 4x4

        // 2x2 Balanced mode (`maxFrag = 2`) emits directional 2x1 / 1x2 mid-band and 2x2 outer (zero 4x4)
        SfFlatVrsMapStats stBal{};
        sfVrSceneVrsGenerateEyeMap(mapL.data(), eyeW, eyeH, 0.50f, 0.50f, 0.20f, 0.36f, 2u, true, &stBal);
        CHECK(stBal.tiles1x1 > 0u && stBal.tiles2x2 > 0u && stBal.tiles4x4 == 0u);
        CHECK(mapL[108u * rtW + (108u + 60u)] == 0x04u);  // Horizontal mid-band -> 2x1 (`0x04`)
        CHECK(mapL[(108u + 60u) * rtW + 108u] == 0x01u);  // Vertical mid-band   -> 1x2 (`0x01`)

        // Side-by-Side (`3456 x 1728`) stereo atlas
        const uint32_t sbsW = eyeW * 2u;
        const uint32_t sbsRtW = sbsW / 8u;  // 432 tiles wide
        std::vector<uint8_t> mapSbs(sbsRtW * rtH, 0xFFu);
        SfFlatVrsMapStats stSbs{};
        sfVrSceneVrsGenerateSbsMap(mapSbs.data(), sbsW, eyeH, 0.25f, 0.50f, 0.75f, 0.50f, 0.20f, 0.36f, 4u, true, &stSbs);
        CHECK(mapSbs[108u * sbsRtW + 54u] == 0x00u);            // Left half gaze -> 1x1
        CHECK(mapSbs[108u * sbsRtW + 162u] == 0x0Au);           // Left half periphery -> 4x4
        CHECK(mapSbs[108u * sbsRtW + (216u + 162u)] == 0x00u);  // Right half gaze -> 1x1
        CHECK(mapSbs[108u * sbsRtW + (216u + 54u)] == 0x0Au);   // Right half periphery -> 4x4
        CHECK(stSbs.tiles1x1 == stR.tiles1x1 * 2u);

        // Multiview (`viewMask = 0x3`) conservative stereo union `min(rateL, rateR)`
        std::vector<uint8_t> mapUnion(rtW * rtH, 0xFFu);
        SfFlatVrsMapStats stU{};
        sfVrSceneVrsGenerateStereoUnionMap(mapUnion.data(), eyeW, eyeH, 0.25f, 0.50f, 0.75f, 0.50f, 0.20f, 0.36f, 4u, true, &stU);
        CHECK(mapUnion[108u * rtW + 54u] == 0x00u);   // Left eye fovea protected at 1x1!
        CHECK(mapUnion[108u * rtW + 162u] == 0x00u);  // Right eye fovea ALSO protected at 1x1!
        CHECK(mapUnion[4u * rtW + 4u] == 0x0Au);      // Far top-left corner outside both eyes -> 4x4!
        CHECK(stU.tiles1x1 > stR.tiles1x1);

        // PID-guarded SF_VR_GAZE_ADDR formatting & parsing: rejects unprefixed or foreign-PID addresses BEFORE deref!
        SfVrSharedGazeState sh{};
        sh.magic = kSfVrSharedGazeMagic;
        char envBuf[48] = {};
        sfFormatVrSharedGazeEnv(envBuf, 4242, &sh);
        CHECK(sfParseVrSharedGazeEnv(envBuf, 4242) == &sh);
        CHECK(sfParseVrSharedGazeEnv(envBuf, 4243) == nullptr);
        // Unmapped address `0xdeadbeef0` under a foreign PID MUST return nullptr without dereferencing `0xdeadbeef0`!
        CHECK(sfParseVrSharedGazeEnv("999999:0xdeadbeef0", 4242) == nullptr);
        CHECK(sfParseVrSharedGazeEnv("0xdeadbeef0", 4242) == nullptr);

        // Multi-threaded cross-core seqlock coherence stress test (PR #3 + writer release fences + metadata reader):
        // 1 writer thread publishes 300,000 correlated generations while 4 reader threads spin concurrently across cores
        // verifying BOTH the full gaze reader (`__atomic_thread_fence(__ATOMIC_ACQUIRE)` + `RELAXED` closing seq)
        // AND `sfReadVrSharedGazeMeta` observe ZERO mixed-generation / torn tuples!
        {
            alignas(64) SfVrSharedGazeState shared{};
            shared.magic = kSfVrSharedGazeMagic;
            std::atomic<bool> startFlag{false};
            std::atomic<bool> doneFlag{false};
            std::atomic<uint64_t> acceptedGaze{0ULL};
            std::atomic<uint64_t> acceptedMeta{0ULL};
            std::atomic<uint64_t> tornCount{0ULL};

            auto readerFn = [&](int tid) {
                while (!startFlag.load(std::memory_order_acquire)) {}
                uint64_t localGaze = 0ULL, localMeta = 0ULL;
                while (!doneFlag.load(std::memory_order_relaxed) || localGaze < 64ULL) {
                    // 1. Full gaze reader (exact PR #3 + Flat VRS pattern)
                    uint32_t s0 = __atomic_load_n(&shared.seq, __ATOMIC_ACQUIRE);
                    if ((s0 & 1u) == 0u && s0 != 0u) {
                        float ux0 = 0.0f, uy0 = 0.0f, ux1 = 0.0f, uy1 = 0.0f, rf = 0.0f;
                        uint8_t etAct = 0u, ver = 0u, flg = 0u;
                        uint64_t tsNs = 0ULL;
                        uint32_t fi = 0u;
                        __atomic_load(&shared.srcUvX[0], &ux0, __ATOMIC_RELAXED);
                        __atomic_load(&shared.srcUvY[0], &uy0, __ATOMIC_RELAXED);
                        __atomic_load(&shared.srcUvX[1], &ux1, __ATOMIC_RELAXED);
                        __atomic_load(&shared.srcUvY[1], &uy1, __ATOMIC_RELAXED);
                        __atomic_load(&shared.roiRadiusFrac, &rf, __ATOMIC_RELAXED);
                        etAct = __atomic_load_n(&shared.eyeTrackActive, __ATOMIC_RELAXED);
                        ver   = __atomic_load_n(&shared.version, __ATOMIC_RELAXED);
                        flg   = __atomic_load_n(&shared.flags, __ATOMIC_RELAXED);
                        __atomic_load(&shared.sampleMonoNs, &tsNs, __ATOMIC_RELAXED);
                        fi    = __atomic_load_n(&shared.frameIndex, __ATOMIC_RELAXED);
                        __atomic_thread_fence(__ATOMIC_ACQUIRE);
                        uint32_t s1 = __atomic_load_n(&shared.seq, __ATOMIC_RELAXED);
                        if (s0 == s1) {
                            ++localGaze;
                            const uint32_t g = fi;
                            const float expU0 = static_cast<float>(g & 511u) / 1024.0f;
                            const float expU1 = 1.0f - expU0;
                            const float expV0 = static_cast<float>((g * 7u) & 511u) / 1024.0f;
                            const float expRf = 0.20f + static_cast<float>(g & 31u) * (1.0f / 128.0f);
                            const uint8_t expEt = static_cast<uint8_t>(g & 1u);
                            const uint8_t expFl = static_cast<uint8_t>((g >> 1u) & 3u);
                            const uint64_t expTs = 0x100000000ULL * static_cast<uint64_t>(g) + static_cast<uint64_t>(g ^ 0x5A5Au);
                            if (g == 0u || ver != kSfVrSharedGazeVersion ||
                                ux0 != expU0 || ux1 != expU1 || uy0 != expV0 || uy1 != (1.0f - expV0) ||
                                rf != expRf || etAct != expEt || flg != expFl || tsNs != expTs) {
                                tornCount.fetch_add(1ULL, std::memory_order_relaxed);
                            }
                        }
                    }

                    // 2. Validated metadata tuple reader (`sfReadVrSharedGazeMeta`)
                    if (((localGaze + static_cast<uint64_t>(tid)) & 1ULL) == 0ULL) {
                        SfVrSharedGazeMetaSnapshot m{};
                        if (sfReadVrSharedGazeMeta(&shared, m)) {
                            ++localMeta;
                            const uint32_t g = m.frameIndex;
                            const uint16_t expW = static_cast<uint16_t>(1440u + (g & 15u) * 16u);
                            const uint16_t expH = static_cast<uint16_t>(1440u + (g & 15u) * 32u);
                            const uint64_t expI0 = 0xABC0000000000000ULL | static_cast<uint64_t>(g);
                            const uint64_t expI1 = 0xDEF0000000000000ULL | (static_cast<uint64_t>(g) << 4u);
                            if (g == 0u || m.eyeRenderW != expW || m.eyeRenderH != expH ||
                                m.submitImg[0] != expI0 || m.submitImg[1] != expI1) {
                                tornCount.fetch_add(1ULL, std::memory_order_relaxed);
                            }
                        }
                    }
                }
                acceptedGaze.fetch_add(localGaze, std::memory_order_relaxed);
                acceptedMeta.fetch_add(localMeta, std::memory_order_relaxed);
            };

            std::thread r0(readerFn, 0), r1(readerFn, 1), r2(readerFn, 2), r3(readerFn, 3);
            startFlag.store(true, std::memory_order_release);

            for (uint32_t g = 1u; g <= 300000u; ++g) {
                const float u0 = static_cast<float>(g & 511u) / 1024.0f;
                const float u1 = 1.0f - u0;
                const float v0 = static_cast<float>((g * 7u) & 511u) / 1024.0f;
                const float v1 = 1.0f - v0;
                const float rf = 0.20f + static_cast<float>(g & 31u) * (1.0f / 128.0f);
                const uint8_t et = static_cast<uint8_t>(g & 1u);
                const uint8_t fl = static_cast<uint8_t>((g >> 1u) & 3u);
                const uint64_t ts = 0x100000000ULL * static_cast<uint64_t>(g) + static_cast<uint64_t>(g ^ 0x5A5Au);
                const uint16_t ew = static_cast<uint16_t>(1440u + (g & 15u) * 16u);
                const uint16_t eh = static_cast<uint16_t>(1440u + (g & 15u) * 32u);
                const uint64_t i0 = 0xABC0000000000000ULL | static_cast<uint64_t>(g);
                const uint64_t i1 = 0xDEF0000000000000ULL | (static_cast<uint64_t>(g) << 4u);

                sfBeginVrSharedGazeWrite(shared);
                __atomic_store(&shared.srcUvX[0], &u0, __ATOMIC_RELAXED);
                __atomic_store(&shared.srcUvX[1], &u1, __ATOMIC_RELAXED);
                __atomic_store(&shared.srcUvY[0], &v0, __ATOMIC_RELAXED);
                __atomic_store(&shared.srcUvY[1], &v1, __ATOMIC_RELAXED);
                __atomic_store(&shared.roiRadiusFrac, &rf, __ATOMIC_RELAXED);
                __atomic_store_n(&shared.eyeTrackActive, et, __ATOMIC_RELAXED);
                __atomic_store_n(&shared.eyeTrackHwValid, et, __ATOMIC_RELAXED);
                __atomic_store_n(&shared.version, kSfVrSharedGazeVersion, __ATOMIC_RELAXED);
                __atomic_store_n(&shared.flags, fl, __ATOMIC_RELAXED);
                __atomic_store(&shared.sampleMonoNs, &ts, __ATOMIC_RELAXED);
                __atomic_store_n(&shared.eyeRenderW, ew, __ATOMIC_RELAXED);
                __atomic_store_n(&shared.eyeRenderH, eh, __ATOMIC_RELAXED);
                __atomic_store_n(&shared.frameIndex, g, __ATOMIC_RELAXED);
                __atomic_store_n(&shared.submitImg[0], i0, __ATOMIC_RELAXED);
                __atomic_store_n(&shared.submitImg[1], i1, __ATOMIC_RELAXED);
                sfEndVrSharedGazeWrite(shared);
            }

            doneFlag.store(true, std::memory_order_release);
            r0.join(); r1.join(); r2.join(); r3.join();
            CHECK(tornCount.load() == 0ULL);
            CHECK(acceptedGaze.load() >= 256ULL);
            CHECK(acceptedMeta.load() >= 128ULL);
        }
    }

    if (gFails == 0) {
        std::printf("PASS flat_core_test (all Phase 1 + Trusted Gaze Authority checks ok)\n");
        return 0;
    }
    return 1;
}
