// Phase 1 Unit & Freestanding Conformance Suite for vr/core/{flat_vrs,theater_geometry,theater_session,flat_config}.h
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "core/flat_config.h"
#include "core/flat_vrs.h"
#include "core/theater_geometry.h"
#include "core/theater_session.h"
#include "openvr_min.h"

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

    // 7. Flat config INI parser
    const char* ini = "version=1\nenabled=1\nmode=theater_vrs\neyetrack=1\nfovea_deg=16.5\nmid_deg=30\nmax_fragment=4\ndebug=1\n";
    SfFlatConfig cfg{};
    sfParseFlatConfigIni(ini, std::strlen(ini), cfg);
    CHECK(cfg.enabled && cfg.mode == SF_FLAT_MODE_THEATER_VRS && cfg.eyetrack && cfg.debug);
    CHECK(std::fabs(cfg.foveaDeg - 16.5f) < 1e-4f && std::fabs(cfg.midDeg - 30.0f) < 1e-4f && cfg.maxFragment == 4u);

    if (gFails == 0) {
        std::printf("PASS flat_core_test (all Phase 1 core & ABI checks ok)\n");
        return 0;
    }
    return 1;
}
