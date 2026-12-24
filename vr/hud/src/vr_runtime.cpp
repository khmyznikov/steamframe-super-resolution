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
    SLOT(overlay, kIVROverlayMethods, DestroyOverlay);
    SLOT(overlay, kIVROverlayMethods, SetOverlayAlpha);
    SLOT(overlay, kIVROverlayMethods, SetOverlayTexture);
    SLOT(overlay, kIVROverlayMethods, SetOverlayFromFile);
    SLOT(overlay, kIVROverlayMethods, SetOverlayInputMethod);
    SLOT(overlay, kIVROverlayMethods, SetOverlayMouseScale);
    SLOT(overlay, kIVROverlayMethods, SetOverlayFlag);
    SLOT(overlay, kIVROverlayMethods, SetOverlayWidthInMeters);
    SLOT(overlay, kIVROverlayMethods, SetOverlayTransformTrackedDeviceRelative);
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
    SLOT(system, kIVRSystemMethods, GetOutputDevice);
    SLOT(system, kIVRSystemMethods, GetFloatTrackedDeviceProperty);
    SLOT(system, kIVRSystemMethods, PollNextEvent);
    SLOT(system, kIVRSystemMethods, AcknowledgeQuit_Exiting);
    triedSys026_ = false;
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
