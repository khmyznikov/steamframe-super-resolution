// Mock libopenvr_api.so for headless end-to-end tests of sf_vr_hud's real VR main loop.
//
// Exposes VR_InitInternal2 / VR_GetGenericInterface("FnTable:...") with FnTables laid out from the same
// pinned method-name tables as openvr_min.h, scripted overlay visibility + laser-mouse events, and a call log.
//   SF_MOCK_SCRIPT  e.g. "wait:300;show;wait:400;click:640,300;scroll:-2;wait:300;hide;wait:1000;quit"
//                   (click/move coordinates are top-left panel pixels; converted to OpenVR GL space)
//   SF_MOCK_LOG     file receiving one line per interesting call + a final summary line
//   SF_MOCK_SCENE_APPID  Steam AppID reported as the running scene application (default none)
//   SF_MOCK_HEIGHT  panel height used for the GL-space y flip (default 800)
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iterator>
#include <map>
#include <string>
#include <time.h>
#include <unistd.h>
#include <vector>

#include "openvr_min.h"

using namespace ovr;

namespace {

FILE* gLog = nullptr;
bool gVisible = false;
bool gEverShown = false;
bool gQuit = false;
bool gQuitSent = false;
int gTexturesHidden = 0, gTexturesVisible = 0, gTexturesHiddenAfterShow = 0, gVisibleCalls = 0, gHiddenVisibleCalls = 0;
double gNextStepMs = 0.0;
size_t gStep = 0;
std::vector<std::string> gScript;
std::deque<VREvent_t> gEvents;
std::map<std::string, int> gSettings;
double gStartMs = 0.0;
float gHeight = 800.0f;

double nowMs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec * 1e-6;
}

void logf(const char* fmt, ...) {
    if (!gLog) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(gLog, fmt, ap);
    va_end(ap);
    fputc('\n', gLog);
    fflush(gLog);
}

void pushMouse(uint32_t type, float x, float y) {
    VREvent_t e{};
    e.eventType = type;
    e.data.mouse.x = x;
    e.data.mouse.y = gHeight - y;
    e.data.mouse.button = VRMouseButton_Left;
    gEvents.push_back(e);
}

void advanceScript() {
    double now = nowMs();
    while (gStep < gScript.size() && now >= gNextStepMs) {
        std::string s = gScript[gStep++];
        std::string op = s.substr(0, s.find(':'));
        std::string arg = s.find(':') == std::string::npos ? "" : s.substr(s.find(':') + 1);
        float a = 0, b = 0;
        sscanf(arg.c_str(), "%f,%f", &a, &b);
        VREvent_t e{};
        if (op == "wait") {
            gNextStepMs = now + a;
        } else if (op == "show") {
            gVisible = gEverShown = true;
            e.eventType = VREvent_OverlayShown;
            gEvents.push_back(e);
        } else if (op == "hide") {
            gVisible = false;
            e.eventType = VREvent_OverlayHidden;
            gEvents.push_back(e);
        } else if (op == "move") {
            pushMouse(VREvent_MouseMove, a, b);
        } else if (op == "click") {
            pushMouse(VREvent_MouseMove, a, b);
            pushMouse(VREvent_MouseButtonDown, a, b);
            pushMouse(VREvent_MouseButtonUp, a, b);
            gNextStepMs = now + 50;  // let the HUD consume the click in one poll
        } else if (op == "scroll") {
            e.eventType = VREvent_ScrollDiscrete;
            e.data.scroll.ydelta = a;
            gEvents.push_back(e);
        } else if (op == "quit") {
            gQuit = true;
        }
        logf("script %s", s.c_str());
    }
}

uint64_t stub0() { return 0; }

// ---- IVROverlay
EVROverlayError CreateOverlay(const char* key, const char* name, VROverlayHandle_t* handle) {
    logf("create-overlay %s name=%s", key, name);
    *handle = 0x1003;
    return VROverlayError_None;
}
EVROverlayError CreateDashboardOverlay(const char* key, const char* name, VROverlayHandle_t* main, VROverlayHandle_t* thumb) {
    logf("overlay %s name=%s", key, name);
    *main = 0x1001;
    *thumb = 0x1002;
    return VROverlayError_None;
}
EVROverlayError DestroyOverlay(VROverlayHandle_t h) {
    logf("destroy %llx", static_cast<unsigned long long>(h));
    return VROverlayError_None;
}
EVROverlayError SetOverlayAlpha(VROverlayHandle_t h, float a) {
    logf("alpha %llx %.2f", static_cast<unsigned long long>(h), a);
    return VROverlayError_None;
}
EVROverlayError SetOverlayTransformTrackedDeviceRelative(VROverlayHandle_t h, TrackedDeviceIndex_t dev, const HmdMatrix34_t*) {
    logf("transform-rel %llx dev=%u", static_cast<unsigned long long>(h), dev);
    return VROverlayError_None;
}
EVROverlayError ShowOverlay(VROverlayHandle_t h) {
    logf("show-overlay %llx", static_cast<unsigned long long>(h));
    return VROverlayError_None;
}
EVROverlayError SetOverlayTexture(VROverlayHandle_t h, const Texture_t* t) {
    const auto* vk = static_cast<const VRVulkanTextureData_t*>(t->handle);
    if (gVisible) ++gTexturesVisible;
    else ++gTexturesHidden;
    if (!gVisible && gEverShown) ++gTexturesHiddenAfterShow;
    logf("texture overlay=%llx visible=%d type=%d w=%u h=%u fmt=%u samples=%u image=%d device=%d queue=%d", static_cast<unsigned long long>(h),
         gVisible ? 1 : 0, t->eType, vk->m_nWidth, vk->m_nHeight, vk->m_nFormat, vk->m_nSampleCount, vk->m_nImage ? 1 : 0,
         vk->m_pDevice ? 1 : 0, vk->m_pQueue ? 1 : 0);
    return VROverlayError_None;
}
EVROverlayError SetOverlayFromFile(VROverlayHandle_t h, const char* path) {
    logf("thumbnail overlay=%llx path=%s exists=%d", static_cast<unsigned long long>(h), path, access(path, R_OK) == 0 ? 1 : 0);
    return VROverlayError_None;
}
EVROverlayError SetOverlayInputMethod(VROverlayHandle_t, EVROverlayInputMethod m) {
    logf("inputmethod %d", m);
    return VROverlayError_None;
}
EVROverlayError SetOverlayMouseScale(VROverlayHandle_t, const HmdVector2_t* s) {
    logf("mousescale %.0f %.0f", s->v[0], s->v[1]);
    return VROverlayError_None;
}
EVROverlayError SetOverlayFlag(VROverlayHandle_t, EVROverlayFlags f, bool on) {
    logf("flag %d %d", f, on ? 1 : 0);
    return VROverlayError_None;
}
EVROverlayError SetOverlayWidthInMeters(VROverlayHandle_t, float w) {
    logf("width %.2f", w);
    return VROverlayError_None;
}
EVROverlayError FindOverlay(const char* key, VROverlayHandle_t* handle) {
    const char* thApp = getenv("SF_MOCK_THEATER_APPID");
    if (thApp && thApp[0] != '\0' && key && std::string(key) == (std::string("valve.steam.desktopgame.") + thApp)) {
        if (handle) *handle = 0x2001;
        return VROverlayError_None;
    }
    return static_cast<EVROverlayError>(10);
}
EVROverlayError GetOverlayTextureSize(VROverlayHandle_t h, uint32_t* w, uint32_t* hgt) {
    if (h == 0x2001) {
        if (w) *w = 1920u;
        if (hgt) *hgt = 1080u;
        return VROverlayError_None;
    }
    return static_cast<EVROverlayError>(10);
}
EVROverlayError GetOverlayTextureBounds(VROverlayHandle_t h, VRTextureBounds_t* b) {
    if (h == 0x2001 && b) {
        *b = {0.0f, 0.0f, 1.0f, 1.0f};
        return VROverlayError_None;
    }
    return static_cast<EVROverlayError>(10);
}
bool ComputeOverlayIntersection(VROverlayHandle_t h, const VROverlayIntersectionParams_t* p, VROverlayIntersectionResults_t* r) {
    if (h != 0x2001 || !p || !r) return false;
    if (p->vDirection.v[2] >= -1e-5f) return false;
    const float kScreenZ = -4.20f;
    const float kScreenW = 7.347f;
    const float kScreenH = 4.133f;
    const float kCenterY = 1.60f;
    const float t = (kScreenZ - p->vSource.v[2]) / p->vDirection.v[2];
    if (t <= 0.05f || t >= 250.0f) return false;
    const float hx = p->vSource.v[0] + t * p->vDirection.v[0];
    const float hy = p->vSource.v[1] + t * p->vDirection.v[1];
    const float uOv = (hx + 0.5f * kScreenW) / kScreenW;
    const float vOv = (hy - (kCenterY - 0.5f * kScreenH)) / kScreenH;
    if (uOv < 0.0f || uOv > 1.0f || vOv < 0.0f || vOv > 1.0f) return false;
    r->vPoint.v[0] = hx; r->vPoint.v[1] = hy; r->vPoint.v[2] = kScreenZ;
    r->vNormal.v[0] = 0.0f; r->vNormal.v[1] = 0.0f; r->vNormal.v[2] = 1.0f;
    r->vUVs.v[0] = uOv; r->vUVs.v[1] = vOv;
    r->fDistance = t;
    return true;
}
bool IsOverlayVisible(VROverlayHandle_t h) {
    if (h == 0x2001) {
        const char* thApp = getenv("SF_MOCK_THEATER_APPID");
        return thApp && thApp[0] != '\0';
    }
    advanceScript();
    ++gVisibleCalls;
    if (!gVisible && gEverShown) ++gHiddenVisibleCalls;
    return gVisible;
}
bool IsDashboardVisible() {
    if (const char* d = getenv("SF_MOCK_DASHBOARD_VISIBLE")) return atoi(d) != 0;
    return gVisible;
}
bool PollNextOverlayEvent(VROverlayHandle_t, VREvent_t* e, uint32_t size) {
    advanceScript();
    if (gEvents.empty()) return false;
    std::memset(e, 0, size);
    std::memcpy(e, &gEvents.front(), std::min<size_t>(size, sizeof(VREvent_t)));
    gEvents.pop_front();
    return true;
}
const char* GetOverlayErrorNameFromEnum(EVROverlayError e) { return e == VROverlayError_None ? "None" : "MockError"; }

// ---- IVRApplications
EVRApplicationError AddApplicationManifest(const char* path, bool temp) {
    logf("manifest %s temporary=%d", path, temp ? 1 : 0);
    return VRApplicationError_None;
}
EVRApplicationError RemoveApplicationManifest(const char* path) {
    logf("remove-manifest %s", path);
    return VRApplicationError_None;
}
EVRApplicationError LaunchApplication(const char* key) {
    logf("launch %s", key ? key : "");
    return VRApplicationError_None;
}
EVROverlayError HideOverlay(VROverlayHandle_t h) {
    if (h == 0x1001) gVisible = false;
    logf("hide-overlay %llx", static_cast<unsigned long long>(h));
    return VROverlayError_None;
}
EVRApplicationError IdentifyApplication(uint32_t pid, const char* key) {
    logf("identify pid=%u key=%s", pid, key);
    return VRApplicationError_None;
}
EVRApplicationError SetApplicationAutoLaunch(const char* key, bool on) {
    logf("autolaunch %s %d", key, on ? 1 : 0);
    return VRApplicationError_None;
}
uint32_t GetCurrentSceneProcessId() { return getenv("SF_MOCK_SCENE_APPID") ? 4242u : 0u; }
EVRApplicationError GetApplicationKeyByProcessId(uint32_t pid, char* buf, uint32_t len) {
    const char* id = getenv("SF_MOCK_SCENE_APPID");
    if (pid != 4242 || !id) return static_cast<EVRApplicationError>(100);
    snprintf(buf, len, "steam.app.%s", id);
    return VRApplicationError_None;
}

// ---- IVRSettings
void SetInt32(const char* sec, const char* key, int32_t v, EVRSettingsError* e) {
    gSettings[std::string(sec) + "/" + key] = v;
    logf("setint32 %s %s %d", sec, key, v);
    if (e) *e = VRSettingsError_None;
}
int32_t GetInt32(const char* sec, const char* key, EVRSettingsError* e) {
    auto it = gSettings.find(std::string(sec) + "/" + key);
    if (e) *e = it == gSettings.end() ? static_cast<EVRSettingsError>(2) : VRSettingsError_None;
    return it == gSettings.end() ? 0 : it->second;
}
float GetFloat(const char*, const char*, EVRSettingsError* e) {
    if (e) *e = static_cast<EVRSettingsError>(2);
    return 0.0f;
}
void RemoveKeyInSection(const char* sec, const char* key, EVRSettingsError* e) {
    gSettings.erase(std::string(sec) + "/" + key);
    logf("removekey %s %s", sec, key);
    if (e) *e = VRSettingsError_None;
}

// ---- IVRCompositor
void GetCumulativeStats(Compositor_CumulativeStats* s, uint32_t size) {
    if (size != sizeof(Compositor_CumulativeStats)) logf("ERROR cumulative stats size %u", size);
    std::memset(s, 0, size);
    double t = (nowMs() - gStartMs) * 1e-3;
    s->m_nPid = 4242;
    s->m_nNumFrameSubmits = static_cast<uint32_t>(t * 118.0);
    s->m_nNumFramePresents = static_cast<uint32_t>(t * 120.0);
    s->m_nNumReprojectedFrames = static_cast<uint32_t>(t * 2.0);
    s->m_nNumDroppedFrames = 0;
}
bool GetFrameTiming(Compositor_FrameTiming* t, uint32_t) {
    if (t->m_nSize != sizeof(Compositor_FrameTiming)) {
        logf("ERROR frame timing m_nSize %u", t->m_nSize);
        return false;
    }
    t->m_flTotalRenderGpuMs = 6.5f;
    return true;
}
uint32_t GetVulkanInstanceExtensionsRequired(char* buf, uint32_t n) {
    if (buf && n) buf[0] = 0;
    return 1;
}
uint32_t GetVulkanDeviceExtensionsRequired(VkPhysicalDevice_T*, char* buf, uint32_t n) {
    if (buf && n) buf[0] = 0;
    return 1;
}

// ---- IVRSystem
HmdMatrix44_t GetProjectionMatrix(EVREye, float zNear, float zFar) {
    HmdMatrix44_t p{};
    p.m[0][0] = 1.0f;
    p.m[1][1] = 1.0f;
    p.m[2][2] = -zFar / (zFar - zNear);
    p.m[2][3] = -(zFar * zNear) / (zFar - zNear);
    p.m[3][2] = -1.0f;
    return p;
}
HmdMatrix34_t GetEyeToHeadTransform(EVREye eye) {
    HmdMatrix34_t m{};
    m.m[0][0] = 1.0f; m.m[1][1] = 1.0f; m.m[2][2] = 1.0f;
    m.m[0][3] = (eye == Eye_Left) ? -0.0315f : 0.0315f;
    return m;
}
void GetDeviceToAbsoluteTrackingPose(ETrackingUniverseOrigin, float, TrackedDevicePose_t* poses, uint32_t count) {
    if (!poses || count == 0) return;
    std::memset(poses, 0, sizeof(TrackedDevicePose_t) * count);
    poses[0].bDeviceIsConnected = true;
    poses[0].bPoseIsValid = true;
    poses[0].mDeviceToAbsoluteTracking.m[0][0] = 1.0f;
    poses[0].mDeviceToAbsoluteTracking.m[1][1] = 1.0f;
    poses[0].mDeviceToAbsoluteTracking.m[2][2] = 1.0f;
    poses[0].mDeviceToAbsoluteTracking.m[1][3] = 1.6f;
}
void GetOutputDevice(uint64_t* dev, ETextureType type, VkInstance_T* inst) {
    logf("outputdevice type=%d instance=%d", type, inst ? 1 : 0);
    *dev = 0;
}
float GetFloatTrackedDeviceProperty(TrackedDeviceIndex_t, ETrackedDeviceProperty p, ETrackedPropertyError* e) {
    if (e) *e = TrackedProp_Success;
    return p == Prop_DisplayFrequency_Float ? 120.0f : 0.0f;
}
bool PollNextEvent(VREvent_t* e, uint32_t size) {
    if (size != sizeof(VREvent_t)) logf("ERROR VREvent_t size %u", size);
    advanceScript();
    if (gQuit && !gQuitSent) {
        gQuitSent = true;
        std::memset(e, 0, size);
        e->eventType = VREvent_Quit;
        return true;
    }
    return false;
}
void AcknowledgeQuit_Exiting() { logf("quit-ack"); }

template <size_t N>
struct Table {
    void* slots[N];
    explicit Table(const char* const (&names)[N]) : names_(names) {
        for (size_t i = 0; i < N; ++i) slots[i] = reinterpret_cast<void*>(&stub0);
    }
    template <typename F>
    void set(const char* name, F f) {
        int idx = methodIndex(names_, name);
        if (idx >= 0) slots[idx] = reinterpret_cast<void*>(f);
    }
    const char* const (&names_)[N];
};

Table<std::size(kIVROverlayMethods)> gOverlay(kIVROverlayMethods);
Table<std::size(kIVRApplicationsMethods)> gApps(kIVRApplicationsMethods);
Table<std::size(kIVRSettingsMethods)> gSettingsTbl(kIVRSettingsMethods);
Table<std::size(kIVRCompositorMethods)> gCompositor(kIVRCompositorMethods);
Table<std::size(kIVRSystemMethods)> gSystem(kIVRSystemMethods);

}  // namespace

extern "C" {

__attribute__((visibility("default"))) uint32_t VR_InitInternal2(EVRInitError* err, EVRApplicationType type, const char*) {
    gStartMs = nowMs();
    gNextStepMs = gStartMs;
    if (const char* p = getenv("SF_MOCK_LOG")) gLog = fopen(p, "w");
    if (const char* h = getenv("SF_MOCK_HEIGHT")) gHeight = static_cast<float>(atof(h));
    if (const char* s = getenv("SF_MOCK_SCRIPT")) {
        std::string all = s, cur;
        for (char c : all) {
            if (c == ';') {
                if (!cur.empty()) gScript.push_back(cur);
                cur.clear();
            } else {
                cur += c;
            }
        }
        if (!cur.empty()) gScript.push_back(cur);
    }
    gOverlay.set("CreateOverlay", &CreateOverlay);
    gOverlay.set("CreateDashboardOverlay", &CreateDashboardOverlay);
    gOverlay.set("FindOverlay", &FindOverlay);
    gOverlay.set("DestroyOverlay", &DestroyOverlay);
    gOverlay.set("SetOverlayAlpha", &SetOverlayAlpha);
    gOverlay.set("SetOverlayTransformTrackedDeviceRelative", &SetOverlayTransformTrackedDeviceRelative);
    gOverlay.set("ShowOverlay", &ShowOverlay);
    gOverlay.set("SetOverlayTexture", &SetOverlayTexture);
    gOverlay.set("SetOverlayFromFile", &SetOverlayFromFile);
    gOverlay.set("SetOverlayInputMethod", &SetOverlayInputMethod);
    gOverlay.set("SetOverlayMouseScale", &SetOverlayMouseScale);
    gOverlay.set("SetOverlayFlag", &SetOverlayFlag);
    gOverlay.set("SetOverlayWidthInMeters", &SetOverlayWidthInMeters);
    gOverlay.set("GetOverlayTextureBounds", &GetOverlayTextureBounds);
    gOverlay.set("ComputeOverlayIntersection", &ComputeOverlayIntersection);
    gOverlay.set("GetOverlayTextureSize", &GetOverlayTextureSize);
    gOverlay.set("HideOverlay", &HideOverlay);
    gOverlay.set("IsOverlayVisible", &IsOverlayVisible);
    gOverlay.set("IsDashboardVisible", &IsDashboardVisible);
    gOverlay.set("PollNextOverlayEvent", &PollNextOverlayEvent);
    gOverlay.set("GetOverlayErrorNameFromEnum", &GetOverlayErrorNameFromEnum);
    gApps.set("AddApplicationManifest", &AddApplicationManifest);
    gApps.set("RemoveApplicationManifest", &RemoveApplicationManifest);
    gApps.set("LaunchApplication", &LaunchApplication);
    gApps.set("IdentifyApplication", &IdentifyApplication);
    gApps.set("SetApplicationAutoLaunch", &SetApplicationAutoLaunch);
    gApps.set("GetCurrentSceneProcessId", &GetCurrentSceneProcessId);
    gApps.set("GetApplicationKeyByProcessId", &GetApplicationKeyByProcessId);
    gSettingsTbl.set("SetInt32", &SetInt32);
    gSettingsTbl.set("GetInt32", &GetInt32);
    gSettingsTbl.set("GetFloat", &GetFloat);
    gSettingsTbl.set("RemoveKeyInSection", &RemoveKeyInSection);
    gCompositor.set("GetCumulativeStats", &GetCumulativeStats);
    gCompositor.set("GetFrameTiming", &GetFrameTiming);
    gCompositor.set("GetVulkanInstanceExtensionsRequired", &GetVulkanInstanceExtensionsRequired);
    gCompositor.set("GetVulkanDeviceExtensionsRequired", &GetVulkanDeviceExtensionsRequired);
    gSystem.set("GetProjectionMatrix", &GetProjectionMatrix);
    gSystem.set("GetEyeToHeadTransform", &GetEyeToHeadTransform);
    gSystem.set("GetDeviceToAbsoluteTrackingPose", &GetDeviceToAbsoluteTrackingPose);
    gSystem.set("GetOutputDevice", &GetOutputDevice);
    gSystem.set("GetFloatTrackedDeviceProperty", &GetFloatTrackedDeviceProperty);
    gSystem.set("PollNextEvent", &PollNextEvent);
    gSystem.set("AcknowledgeQuit_Exiting", &AcknowledgeQuit_Exiting);
    logf("init type=%d", type);
    *err = VRInitError_None;
    return 1;
}

__attribute__((visibility("default"))) uint32_t VR_InitInternal(EVRInitError* err, EVRApplicationType type) {
    return VR_InitInternal2(err, type, nullptr);
}

__attribute__((visibility("default"))) void VR_ShutdownInternal() {
    logf("summary textures_visible=%d textures_hidden=%d textures_hidden_after_show=%d visible_polls=%d hidden_polls=%d",
         gTexturesVisible, gTexturesHidden, gTexturesHiddenAfterShow, gVisibleCalls, gHiddenVisibleCalls);
    if (gLog) fclose(gLog);
    gLog = nullptr;
}

__attribute__((visibility("default"))) bool VR_IsInterfaceVersionValid(const char* v) {
    if (!v) return false;
    std::string s(v);
    return s == kIVROverlayVersion || s == kIVRApplicationsVersion || s == kIVRSettingsVersion ||
           s == kIVRCompositorVersion || s == kIVRSystemVersion;
}

__attribute__((visibility("default"))) void* VR_GetGenericInterface(const char* name, EVRInitError* err) {
    std::string n = name;
    *err = VRInitError_None;
    if (n == std::string("FnTable:") + kIVROverlayVersion) return gOverlay.slots;
    if (n == std::string("FnTable:") + kIVRApplicationsVersion) return gApps.slots;
    if (n == std::string("FnTable:") + kIVRSettingsVersion) return gSettingsTbl.slots;
    if (n == std::string("FnTable:") + kIVRCompositorVersion) return gCompositor.slots;
    if (n == std::string("FnTable:") + kIVRSystemVersion) return gSystem.slots;
    logf("ERROR unknown interface %s", name);
    *err = static_cast<EVRInitError>(105);
    return nullptr;
}

}  // extern "C"
