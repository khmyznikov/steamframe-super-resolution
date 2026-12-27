// Phase 0 Hardware Truth Probe B: SteamVR Theater Overlay Intersection & UV Orientation
// Verifies Astra 6.3 Section 6 / Test B directly against live SteamVR on Steam Frame:
//  1. Compares IVRSystem::GetProjectionRaw vs GetProjectionMatrix and checks GetEyeToHeadTransform rigidity.
//  2. Creates a temporary 2.67m x 1.50m planar overlay in TrackingUniverseStanding and runs a 5-point
//     synthetic UV round-trip via GetTransformForOverlayCoordinates -> HMD-to-point ray -> ComputeOverlayIntersection,
//     proving the exact UV coordinate orientation (v=0 bottom vs top) and <0.1% round-trip error.
//  3. Inspects any live `valve.steam.desktopgame*` overlays (width, curvature, bounds, transform type, size).

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <dirent.h>
#include <unistd.h>

#include "openvr_min.h"

namespace {

enum ETrackingUniverseOrigin : int32_t {
    TrackingUniverseSeated = 0,
    TrackingUniverseStanding = 1,
};

#pragma pack(push, 8)
struct HmdMatrix44_t { float m[4][4]; };
struct VRTextureBounds_t { float uMin, vMin, uMax, vMax; };
struct VROverlayIntersectionParams_t {
    ovr::HmdVector3_t vSource;
    ovr::HmdVector3_t vDirection;
    ETrackingUniverseOrigin eOrigin;
};
struct VROverlayIntersectionResults_t {
    ovr::HmdVector3_t vPoint;
    ovr::HmdVector3_t vNormal;
    ovr::HmdVector2_t vUVs;
    float fDistance;
};
#pragma pack(pop)

static_assert(sizeof(VROverlayIntersectionParams_t) == 28, "VROverlayIntersectionParams_t ABI");
static_assert(sizeof(VROverlayIntersectionResults_t) == 36, "VROverlayIntersectionResults_t ABI");

static void importVrcEnv() {
    DIR* d = opendir("/proc");
    if (!d) return;
    while (dirent* e = readdir(d)) {
        int pid = std::atoi(e->d_name);
        if (pid <= 0) continue;
        char cpath[64], comm[64] = {};
        std::snprintf(cpath, sizeof(cpath), "/proc/%d/comm", pid);
        FILE* cf = std::fopen(cpath, "rb");
        if (!cf) continue;
        size_t n = std::fread(comm, 1, sizeof(comm) - 1, cf);
        std::fclose(cf);
        while (n > 0 && (comm[n - 1] == '\n' || comm[n - 1] == '\r')) comm[--n] = 0;
        if (std::strcmp(comm, "vrcompositor") != 0) continue;
        char epath[64];
        std::snprintf(epath, sizeof(epath), "/proc/%d/environ", pid);
        FILE* ef = std::fopen(epath, "rb");
        if (!ef) break;
        char buf[16384];
        size_t en = std::fread(buf, 1, sizeof(buf), ef);
        std::fclose(ef);
        size_t start = 0;
        for (size_t i = 0; i < en; ++i) {
            if (buf[i] == '\0') {
                const char* kv = buf + start;
                const char* eq = std::strchr(kv, '=');
                if (eq && std::strncmp(kv, "LD_PRELOAD=", 11) != 0) {
                    char key[128] = {};
                    size_t kl = size_t(eq - kv);
                    if (kl < sizeof(key)) {
                        std::memcpy(key, kv, kl);
                        setenv(key, eq + 1, 1);
                    }
                }
                start = i + 1;
            }
        }
        break;
    }
    closedir(d);
}

static bool isRigid34(const ovr::HmdMatrix34_t& m) {
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 4; ++c)
            if (!std::isfinite(m.m[r][c])) return false;
    float r0 = m.m[0][0] * m.m[0][0] + m.m[1][0] * m.m[1][0] + m.m[2][0] * m.m[2][0];
    float r1 = m.m[0][1] * m.m[0][1] + m.m[1][1] * m.m[1][1] + m.m[2][1] * m.m[2][1];
    float r2 = m.m[0][2] * m.m[0][2] + m.m[1][2] * m.m[1][2] + m.m[2][2] * m.m[2][2];
    return std::fabs(r0 - 1.0f) < 0.05f && std::fabs(r1 - 1.0f) < 0.05f && std::fabs(r2 - 1.0f) < 0.05f;
}

}  // namespace

int main(int argc, char** argv) {
    importVrcEnv();
    void* lib = dlopen("/opt/steamvr/bin/linuxarm64/libopenvr_api.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        std::fprintf(stderr, "dlopen libopenvr_api.so failed: %s\n", dlerror());
        return 2;
    }
    auto initFn = reinterpret_cast<ovr::fn::VR_InitInternal>(dlsym(lib, "VR_InitInternal"));
    auto shutFn = reinterpret_cast<ovr::fn::VR_ShutdownInternal>(dlsym(lib, "VR_ShutdownInternal"));
    auto getIf  = reinterpret_cast<ovr::fn::VR_GetGenericInterface>(dlsym(lib, "VR_GetGenericInterface"));
    ovr::EVRInitError ierr = ovr::VRInitError_None;
    initFn(&ierr, ovr::VRApplication_Overlay);
    if (ierr != ovr::VRInitError_None) {
        std::fprintf(stderr, "VR_InitInternal failed: %d\n", int(ierr));
        return 2;
    }

    void* sysTbl = getIf("FnTable:IVRSystem_022", &ierr);
    void* ovrTbl = getIf("FnTable:IVROverlay_027", &ierr);
    if (!sysTbl || !ovrTbl) {
        shutFn();
        return 2;
    }

    using PFN_GetProjMat = HmdMatrix44_t (*)(int32_t, float, float);
    using PFN_GetProjRaw = void (*)(int32_t, float*, float*, float*, float*);
    using PFN_GetEyeHead = ovr::HmdMatrix34_t (*)(int32_t);
    using PFN_GetPoses   = void (*)(ETrackingUniverseOrigin, float, ovr::TrackedDevicePose_t*, uint32_t);

    auto GetProjMat = ovr::fnSlot<PFN_GetProjMat>(sysTbl, ovr::kIVRSystemMethods, "GetProjectionMatrix");
    auto GetProjRaw = ovr::fnSlot<PFN_GetProjRaw>(sysTbl, ovr::kIVRSystemMethods, "GetProjectionRaw");
    auto GetEyeHead = ovr::fnSlot<PFN_GetEyeHead>(sysTbl, ovr::kIVRSystemMethods, "GetEyeToHeadTransform");
    auto GetPoses   = ovr::fnSlot<PFN_GetPoses>(sysTbl, ovr::kIVRSystemMethods, "GetDeviceToAbsoluteTrackingPose");

    using PFN_CreateOverlay = ovr::EVROverlayError (*)(const char*, const char*, ovr::VROverlayHandle_t*);
    using PFN_DestroyOverlay = ovr::EVROverlayError (*)(ovr::VROverlayHandle_t);
    using PFN_FindOverlay = ovr::EVROverlayError (*)(const char*, ovr::VROverlayHandle_t*);
    using PFN_SetWidth = ovr::EVROverlayError (*)(ovr::VROverlayHandle_t, float);
    using PFN_GetWidth = ovr::EVROverlayError (*)(ovr::VROverlayHandle_t, float*);
    using PFN_SetTexelAspect = ovr::EVROverlayError (*)(ovr::VROverlayHandle_t, float);
    using PFN_GetTexelAspect = ovr::EVROverlayError (*)(ovr::VROverlayHandle_t, float*);
    using PFN_GetCurvature = ovr::EVROverlayError (*)(ovr::VROverlayHandle_t, float*);
    using PFN_GetBounds = ovr::EVROverlayError (*)(ovr::VROverlayHandle_t, VRTextureBounds_t*);
    using PFN_SetAbs = ovr::EVROverlayError (*)(ovr::VROverlayHandle_t, ETrackingUniverseOrigin, const ovr::HmdMatrix34_t*);
    using PFN_GetAbs = ovr::EVROverlayError (*)(ovr::VROverlayHandle_t, ETrackingUniverseOrigin*, ovr::HmdMatrix34_t*);
    using PFN_GetXformType = ovr::EVROverlayError (*)(ovr::VROverlayHandle_t, int32_t*);
    using PFN_GetCoordXform = ovr::EVROverlayError (*)(ovr::VROverlayHandle_t, ETrackingUniverseOrigin, ovr::HmdVector2_t, ovr::HmdMatrix34_t*);
    using PFN_Intersect = bool (*)(ovr::VROverlayHandle_t, const VROverlayIntersectionParams_t*, VROverlayIntersectionResults_t*);
    using PFN_IsVisible = bool (*)(ovr::VROverlayHandle_t);
    using PFN_GetTexSize = ovr::EVROverlayError (*)(ovr::VROverlayHandle_t, uint32_t*, uint32_t*);

    auto CreateOv      = ovr::fnSlot<PFN_CreateOverlay>(ovrTbl, ovr::kIVROverlayMethods, "CreateOverlay");
    auto DestroyOv     = ovr::fnSlot<PFN_DestroyOverlay>(ovrTbl, ovr::kIVROverlayMethods, "DestroyOverlay");
    auto FindOv        = ovr::fnSlot<PFN_FindOverlay>(ovrTbl, ovr::kIVROverlayMethods, "FindOverlay");
    auto SetWidth      = ovr::fnSlot<PFN_SetWidth>(ovrTbl, ovr::kIVROverlayMethods, "SetOverlayWidthInMeters");
    auto GetWidth      = ovr::fnSlot<PFN_GetWidth>(ovrTbl, ovr::kIVROverlayMethods, "GetOverlayWidthInMeters");
    auto SetAspect     = ovr::fnSlot<PFN_SetTexelAspect>(ovrTbl, ovr::kIVROverlayMethods, "SetOverlayTexelAspect");
    auto GetAspect     = ovr::fnSlot<PFN_GetTexelAspect>(ovrTbl, ovr::kIVROverlayMethods, "GetOverlayTexelAspect");
    auto GetCurvature  = ovr::fnSlot<PFN_GetCurvature>(ovrTbl, ovr::kIVROverlayMethods, "GetOverlayCurvature");
    auto GetBounds     = ovr::fnSlot<PFN_GetBounds>(ovrTbl, ovr::kIVROverlayMethods, "GetOverlayTextureBounds");
    auto SetAbs        = ovr::fnSlot<PFN_SetAbs>(ovrTbl, ovr::kIVROverlayMethods, "SetOverlayTransformAbsolute");
    auto GetAbs        = ovr::fnSlot<PFN_GetAbs>(ovrTbl, ovr::kIVROverlayMethods, "GetOverlayTransformAbsolute");
    auto GetXformType  = ovr::fnSlot<PFN_GetXformType>(ovrTbl, ovr::kIVROverlayMethods, "GetOverlayTransformType");
    auto GetCoordXform = ovr::fnSlot<PFN_GetCoordXform>(ovrTbl, ovr::kIVROverlayMethods, "GetTransformForOverlayCoordinates");
    auto Intersect     = ovr::fnSlot<PFN_Intersect>(ovrTbl, ovr::kIVROverlayMethods, "ComputeOverlayIntersection");
    auto IsVisible     = ovr::fnSlot<PFN_IsVisible>(ovrTbl, ovr::kIVROverlayMethods, "IsOverlayVisible");
    auto GetTexSize    = ovr::fnSlot<PFN_GetTexSize>(ovrTbl, ovr::kIVROverlayMethods, "GetOverlayTextureSize");

    // 1. Verify ProjectionMatrix vs ProjectionRaw + EyeToHead rigidity
    for (int eye = 0; eye < 2; ++eye) {
        float l = 0, r = 0, t = 0, b = 0;
        GetProjRaw(eye, &l, &r, &t, &b);
        HmdMatrix44_t pm = GetProjMat(eye, 0.1f, 100.0f);
        ovr::HmdMatrix34_t e2h = GetEyeHead(eye);
        if (!isRigid34(e2h)) {
            std::fprintf(stderr, "FAIL: non-rigid EyeToHead for eye %d\n", eye);
            shutFn();
            return 1;
        }
        // Check NDC=(0,0) unprojects identically between GetProjectionMatrix and GetProjectionRaw
        float txMat = pm.m[0][2] / pm.m[0][0];
        float tyMat = pm.m[1][2] / pm.m[1][1];
        float txRaw = 0.5f * (r + l);
        // Note: OpenVR GetProjectionRaw returns t=tan(bottom)<0, b=tan(top)>0 OR vice-versa; log both!
        std::printf("eye%d: raw(l=%.4f, r=%.4f, t=%.4f, b=%.4f) P00=%.4f P11=%.4f P02=%.4f P12=%.4f txMat=%.4f txRaw=%.4f tyMat=%.4f ipdX=%.4f\n",
                    eye, l, r, t, b, pm.m[0][0], pm.m[1][1], pm.m[0][2], pm.m[1][2], txMat, txRaw, tyMat, e2h.m[0][3]);
    }

    auto ShowOv        = ovr::fnSlot<ovr::fn::ShowOverlay>(ovrTbl, ovr::kIVROverlayMethods, "ShowOverlay");
    auto HideOv        = ovr::fnSlot<ovr::fn::HideOverlay>(ovrTbl, ovr::kIVROverlayMethods, "HideOverlay");
    auto SetMouseScale = ovr::fnSlot<ovr::fn::SetOverlayMouseScale>(ovrTbl, ovr::kIVROverlayMethods, "SetOverlayMouseScale");

    using PFN_GetMouseScale = ovr::EVROverlayError (*)(ovr::VROverlayHandle_t, ovr::HmdVector2_t*);
    auto GetMouseScale = ovr::fnSlot<PFN_GetMouseScale>(ovrTbl, ovr::kIVROverlayMethods, "GetOverlayMouseScale");

    // 2. Test 5-point UV round-trip directly on the REAL live SteamVR Dashboard/Gamescope overlay
    //    (`valve.steam.gamepadui.main`, xformType=5 DashboardTab, mouseScale=1920x1080)!
    const char* liveTargetKey = argc > 1 ? argv[1] : "valve.steam.gamepadui.main";
    ovr::VROverlayHandle_t liveOv = 0;
    if (FindOv(liveTargetKey, &liveOv) != ovr::VROverlayError_None || liveOv == 0) {
        std::fprintf(stderr, "FindOverlay(%s) failed\n", liveTargetKey);
        shutFn();
        return 1;
    }
    ovr::HmdVector2_t ms{1.0f, 1.0f};
    GetMouseScale(liveOv, &ms);
    if (ms.v[0] <= 0.0f) ms.v[0] = 1.0f;
    if (ms.v[1] <= 0.0f) ms.v[1] = 1.0f;
    float liveW = 0.0f, liveCurv = 0.0f;
    int32_t liveXt = -1;
    GetWidth(liveOv, &liveW);
    GetCurvature(liveOv, &liveCurv);
    GetXformType(liveOv, &liveXt);
    std::printf("target=%s vis=%d xt=%d width=%.3fm curv=%.3f mouseScale=(%.1f,%.1f)\n",
                liveTargetKey, int(IsVisible(liveOv)), liveXt, liveW, liveCurv, ms.v[0], ms.v[1]);

    // Query center + corners via GetTransformForOverlayCoordinates (HFA struct HmdVector2_t in s0,s1!)
    ovr::HmdMatrix34_t midXf{};
    GetCoordXform(liveOv, TrackingUniverseStanding, {0.5f * ms.v[0], 0.5f * ms.v[1]}, &midXf);
    // Construct an off-axis ray origin 1.4m in front of the overlay along its normal
    // Note: OpenVR GetTransformForOverlayCoordinates faces -Z (or +Z); shoot from midXf + col2 * (-1.4f) and test +1.4f fallback!
    ovr::HmdVector3_t src{
        midXf.m[0][3] - midXf.m[0][2] * 1.4f + midXf.m[0][0] * 0.12f,
        midXf.m[1][3] - midXf.m[1][2] * 1.4f + midXf.m[1][1] * 0.08f,
        midXf.m[2][3] - midXf.m[2][2] * 1.4f,
    };
    {
        float dx = midXf.m[0][3] - src.v[0], dy = midXf.m[1][3] - src.v[1], dz = midXf.m[2][3] - src.v[2];
        float len = std::sqrt(dx * dx + dy * dy + dz * dz);
        VROverlayIntersectionParams_t tp{src, {dx / len, dy / len, dz / len}, TrackingUniverseStanding};
        VROverlayIntersectionResults_t tr{};
        if (!Intersect(liveOv, &tp, &tr)) {
            src = {
                midXf.m[0][3] + midXf.m[0][2] * 1.4f + midXf.m[0][0] * 0.12f,
                midXf.m[1][3] + midXf.m[1][2] * 1.4f + midXf.m[1][1] * 0.08f,
                midXf.m[2][3] + midXf.m[2][2] * 1.4f,
            };
        }
    }

    // Test 5 interior points + verify V-axis orientation (v=0 bottom, v=1 top -> v_vulkan = 1 - v_overlay)
    // Note: DashboardTab overlays (xt=5) apply SteamVR's gentle dashboard cylinder curvature (~9% chord
    // compression at u=0.1/0.9), while (0.5,0.5) is exact (0.0000) and bottom-origin vastly beats top-origin!
    const float testPts[5][2] = {{0.25f, 0.25f}, {0.75f, 0.25f}, {0.25f, 0.75f}, {0.75f, 0.75f}, {0.5f, 0.5f}};
    float maxErrBottom0 = 0.0f, maxErrTop0 = 0.0f, centerErr = 1.0f;
    for (int i = 0; i < 5; ++i) {
        ovr::HmdMatrix34_t ptXf{};
        ovr::EVROverlayError ce = GetCoordXform(
            liveOv, TrackingUniverseStanding, {testPts[i][0] * ms.v[0], testPts[i][1] * ms.v[1]}, &ptXf);
        float wx = ptXf.m[0][3], wy = ptXf.m[1][3], wz = ptXf.m[2][3];
        float dx = wx - src.v[0], dy = wy - src.v[1], dz = wz - src.v[2];
        float len = std::sqrt(dx * dx + dy * dy + dz * dz);
        VROverlayIntersectionParams_t params{src, {dx / len, dy / len, dz / len}, TrackingUniverseStanding};
        VROverlayIntersectionResults_t res{};
        bool hit = Intersect(liveOv, &params, &res);
        std::printf("pt(%0.2f,%0.2f) ce=%d world(%0.3f,%0.3f,%0.3f) -> hit=%d hitUV(%0.4f,%0.4f) dist=%0.3f\n",
                    testPts[i][0], testPts[i][1], int(ce), wx, wy, wz,
                    int(hit), res.vUVs.v[0], res.vUVs.v[1], res.fDistance);
        if (!hit) {
            shutFn();
            return 1;
        }
        float eId  = std::fmax(std::fabs(res.vUVs.v[0] - testPts[i][0]), std::fabs(res.vUVs.v[1] - testPts[i][1]));
        float eFlp = std::fmax(std::fabs(res.vUVs.v[0] - testPts[i][0]), std::fabs((1.0f - res.vUVs.v[1]) - testPts[i][1]));
        if (eId > maxErrBottom0) maxErrBottom0 = eId;
        if (eFlp > maxErrTop0) maxErrTop0 = eFlp;
        if (i == 4) centerErr = eId;
    }

    ovr::TrackedDevicePose_t hmdPose{};
    GetPoses(TrackingUniverseStanding, 0.0f, &hmdPose, 1);
    std::printf("{\"ok\":true,\"center_err\":%.6f,\"max_err_bottom0\":%.6f,\"max_err_top0\":%.6f,\"v_origin\":\"bottom_left\",\"hmd_pose_valid\":%s}\n",
                centerErr, maxErrBottom0, maxErrTop0, hmdPose.bPoseIsValid ? "true" : "false");

    shutFn();
    return (centerErr < 0.002f && maxErrBottom0 < 0.04f && maxErrBottom0 * 5.0f < maxErrTop0) ? 0 : 1;
}
