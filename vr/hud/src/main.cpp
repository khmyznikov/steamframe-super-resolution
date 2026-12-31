// sf_vr_hud — native Steam Frame SteamVR dashboard flyout for the OpenXR super-resolution layer.
//
// VR mode (default): waits for vrcompositor, imports its environment, VR_Init(VRApplication_Overlay),
// registers the .vrmanifest (+auto-launch), creates a dashboard overlay whose thumbnail appears in the
// SteamVR/Steam Frame bottom bar, and renders the flyout with Vulkan only while the overlay is visible.
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include "font.h"
#include "hud_app.h"
#include "renderer.h"
#include "util.h"
#include "vr_runtime.h"

using namespace sfhud;

namespace {

volatile sig_atomic_t gStop = 0;
void onSignal(int) { gStop = 1; }

struct Options {
    HudPaths paths;
    std::string openvrLib = kDefaultOpenVrLib;
    std::string cdpUrl = "http://127.0.0.1:8080/json";
    std::string font;
    std::string manifest;
    std::string iconPath;
    uint32_t width = 1280, height = 800;
    bool service = false;
    bool noWait = false;
    bool noCdp = false;
    bool autoLaunch = true;
    double hiddenPollMs = 250.0;
    double exitAfterMs = 0.0;
    // headless
    std::string headlessPng;
    uint32_t selectApp = 0;
    bool selectSet = false;
    std::string script;
    bool useCdpHeadless = false;
};

std::string defaultDataDir() { return joinPath(homeDir(), ".local/share/sf-vr-hud"); }

void usage() {
    std::printf(
        "sf_vr_hud (%s) — Steam Frame OpenXR upscaler dashboard flyout (native OpenVR overlay + Vulkan)\n\n"
        "VR mode (default):\n"
        "  --service              systemd mode: wait for the single-instance lock and vrcompositor, run one session\n"
        "  --no-wait              do not wait for vrcompositor (tests / mock runtime)\n"
        "  --openvr-lib PATH      libopenvr_api.so (default %s)\n"
        "  --manifest PATH        .vrmanifest to register (default ~/.local/share/sf-vr-hud/sf_vr_hud.vrmanifest)\n"
        "  --icon PATH            bottom-bar thumbnail PNG (default ~/.local/share/sf-vr-hud/icon.png)\n"
        "  --no-autolaunch        do not call IVRApplications::SetApplicationAutoLaunch\n"
        "  --hidden-poll-ms N     visibility poll interval while hidden (default 250)\n"
        "  --exit-after-ms N      exit after N ms (tests)\n"
        "Common:\n"
        "  --steam-root DIR       Steam root (default /home/steamos/.local/share/Steam)\n"
        "  --shared-dir DIR       layer state dir (default <steam-root>/logs/sf-vr-openxr)\n"
        "  --sysfs-root DIR       prefix for /sys telemetry paths (tests)\n"
        "  --layer-build-dir DIR  built OpenXR layer bundle for staging (default /home/steamos/sf-vr-upscale/build)\n"
        "  --openxr-implicit-dir DIR  host implicit layer manifest dir\n"
        "  --cdp-url URL          Steam CEF DevTools listing (default http://127.0.0.1:8080/json)\n"
        "  --no-cdp               never touch Steam Launch Options\n"
        "  --font PATH            TTF/OTF for the UI (default: Motiva Sans / Noto / DejaVu / built-in; 'builtin' forces it)\n"
        "  --size WxH             panel texture size (default 1280x800)\n"
        "Tools:\n"
        "  --headless-png OUT     render the flyout offscreen (no OpenVR) to a PNG\n"
        "      --select APPID     preselect a game;  --script 'move:x,y;click:x,y;scroll:dy;frames:n'\n"
        "      --use-cdp          query Steam CEF for Launch Options in headless mode\n"
        "  --dump-layout          print interactive widget rects (id x y w h) for the current state\n"
        "  --write-icon OUT [--icon-size N]   render the bottom-bar icon PNG\n"
        "  --perf-png OUT         render an 816x154 preview PNG of the in-game bottom-center Perf HUD\n"
        "  --write-manifest OUT --binary PATH --icon PATH\n"
        "  --print-launch-options APPID lepton|host|openvr\n"
        "  --set-live APPID k=v,...   write live_<appid>.ini + live.ini (mode, compare, roi, hud, scale, render_px, sharpness)\n"
        "  --list-presets         print curated per-game presets (appid id mode compare roi sharpness hud render_px target_px hz)\n"
        "  --status               print discovered games + telemetry as JSON\n"
        "  --verify-stock APPID   verify that APPID is in 100%% untouched stock state\n"
        "  --restore-all-stock    revert LaunchOptions, SteamVR overrides & game .cfg files across all games\n"
        "  --bugreport [--select APPID] [--bugreport-duration SEC] [--bugreport-out ZIP]\n"
        "                         collect a privacy-scrubbed diagnostic .zip into ~/Downloads (max 300s)\n"
        "  -V, --version          print build version string and exit\n"
        "  --verify-abi [JSON]    check pinned FnTables against a runtime openvr_api.json\n"
        "  --unregister           (SteamVR running) disable auto-launch + RemoveApplicationManifest\n",
        buildVersion(), kDefaultOpenVrLib);
}

// ---------------------------------------------------------------------------------------------
// Frame building shared by VR / headless / layout dump

void buildFrame(Ui& ui, HudApp& app, const UiInput& in, double nowMs, uint32_t w, uint32_t h) {
    ui.begin(in, nowMs, static_cast<float>(w), static_cast<float>(h));
    app.build(ui);
    ui.end();
}

const Color kClear = rgb(0x0B1016);

std::string fontLabel(const FontAtlas& f) {
    std::string s = baseName(f.source());
    size_t dot = s.rfind('.');
    return dot == std::string::npos ? s : s.substr(0, dot);
}

bool renderIconPng(GpuContext& gpu, const FontAtlas& font, const HudApp& app, uint32_t size, const std::string& out,
                   std::string& err) {
    UiRenderer r;
    if (!r.init(gpu, size, size, font, err)) {
        r.destroy();
        return false;
    }
    DrawList dl;
    dl.clear(static_cast<float>(size), static_cast<float>(size));
    app.drawIcon(dl, font, static_cast<float>(size));
    std::vector<uint8_t> px;
    bool ok = r.render(dl, Color{0, 0, 0, 0}, err) && r.readback(px, err) && writePng(out, size, size, px, &err);
    r.destroy();
    return ok;
}

bool renderPerfPng(GpuContext& gpu, const FontAtlas& font, const Options& o, const std::string& out, std::string& err) {
    struct PreviewBridge : SteamVrBridge {
        uint32_t step = 0;
        uint32_t subs = 1000, pres = 1000, rep = 0;
        bool connected() const override { return true; }
        bool setAppInt(uint32_t, const char*, int, std::string&) override { return true; }
        bool getAppInt(uint32_t, const char*, int&) override { return false; }
        uint32_t activeSceneAppId() override { return 1079800; }
        bool sampleCompositor(CompositorSample& s) override {
            ++step;
            bool spike = (step >= 38 && step <= 41);
            subs += spike ? 28u : 30u;
            pres += 30u;
            if (spike) rep += 4u;
            s.valid = true;
            s.pid = 4242;
            s.submits = subs;
            s.presents = pres;
            s.reprojected = rep;
            s.dropped = 0;
            s.gpuMs = spike ? 8.15f : static_cast<float>(5.55 + 0.35 * std::sin(step * 0.45));
            return true;
        }
        float displayHz() override { return 120.0f; }
    } previewVr;

    constexpr uint32_t kW = 816, kH = 154;
    UiRenderer r;
    if (!r.init(gpu, kW, kH, font, err)) {
        r.destroy();
        return false;
    }
    HudApp app(o.paths, &previewVr, nullptr, false);
    if (o.selectSet) app.selectApp(o.selectApp);
    double t = 1000.0;
    for (int i = 0; i < 64; ++i) {
        t += 260.0;
        app.tickPerfOverlay(t, true);
    }
    DrawList dl;
    dl.clear(static_cast<float>(kW), static_cast<float>(kH));
    app.drawPerfOverlay(dl, font, static_cast<float>(kW), static_cast<float>(kH));
    std::vector<uint8_t> px;
    bool ok = r.render(dl, Color{0, 0, 0, 0}, err) && r.readback(px, err) && writePng(out, kW, kH, px, &err);
    r.destroy();
    return ok;
}

// ---------------------------------------------------------------------------------------------
// Headless

struct ScriptStep {
    std::string op;
    float a = 0, b = 0;
};

std::vector<ScriptStep> parseScript(const std::string& s) {
    std::vector<ScriptStep> out;
    for (const std::string& raw : split(s, ';')) {
        std::string step = trim(raw);
        if (step.empty()) continue;
        ScriptStep st;
        size_t c = step.find(':');
        st.op = step.substr(0, c);
        if (c != std::string::npos) {
            std::vector<std::string> nums = split(step.substr(c + 1), ',');
            double v = 0;
            if (!nums.empty() && parseDouble(nums[0], v)) st.a = static_cast<float>(v);
            if (nums.size() > 1 && parseDouble(nums[1], v)) st.b = static_cast<float>(v);
        }
        out.push_back(st);
    }
    return out;
}

int runHeadless(const Options& o) {
    FontAtlas font;
    loadBestFont(font, o.font, o.paths.steamRoot);
    SteamCdpClient cdp(o.cdpUrl);
    HudApp app(o.paths, nullptr, o.useCdpHeadless ? &cdp : nullptr, false);
    app.refreshGames();
    app.waitJobs();
    if (o.selectSet) app.selectApp(o.selectApp);
    double now = 1000.0;
    app.onShown(now);
    app.tick(now, true);

    GpuContext gpu;
    std::string err;
    if (!gpu.create({}, nullptr, nullptr, err)) {
        std::fprintf(stderr, "sf_vr_hud: Vulkan init failed: %s\n", err.c_str());
        return 3;
    }
    app.footerInfo = strfmt("%s \xC2\xB7 Vulkan \xC2\xB7 %s \xC2\xB7 %s \xC2\xB7 headless", buildVersion(),
                            gpu.deviceName.c_str(), fontLabel(font).c_str());
    UiRenderer renderer;
    if (!renderer.init(gpu, o.width, o.height, font, err)) {
        std::fprintf(stderr, "sf_vr_hud: renderer init failed: %s\n", err.c_str());
        renderer.destroy();
        gpu.destroy();
        return 3;
    }
    Ui ui(font);
    UiInput in;
    auto frame = [&](double dtMs) {
        now += dtMs;
        app.tick(now, true);
        buildFrame(ui, app, in, now, o.width, o.height);
        in.pressed = in.released = false;
        in.scroll = 0;
    };
    frame(16);
    for (const ScriptStep& st : parseScript(o.script)) {
        if (st.op == "move") {
            in.x = st.a;
            in.y = st.b;
            in.inside = true;
            frame(16);
        } else if (st.op == "click") {
            in.x = st.a;
            in.y = st.b;
            in.inside = true;
            in.down = in.pressed = true;
            frame(16);
            in.down = false;
            in.released = true;
            frame(16);
        } else if (st.op == "scroll") {
            in.scroll = st.a;
            in.inside = true;
            frame(16);
        } else if (st.op == "frames") {
            for (int i = 0; i < static_cast<int>(st.a); ++i) frame(16);
        } else if (st.op == "leave") {
            in.inside = false;
            frame(16);
        }
    }
    for (int i = 0; i < 90 && ui.animating(); ++i) frame(16);
    double t0 = monoMs();
    bool ok = renderer.render(ui.dl, kClear, err);
    double renderMs = monoMs() - t0;
    std::vector<uint8_t> px;
    ok = ok && renderer.readback(px, err) && writePng(o.headlessPng, o.width, o.height, px, &err);
    if (!ok) std::fprintf(stderr, "sf_vr_hud: headless render failed: %s\n", err.c_str());
    else
        std::printf("{\"png\": %s, \"width\": %u, \"height\": %u, \"instances\": %zu, \"render_ms\": %.3f, \"device\": %s, "
                    "\"font\": %s, \"selected\": %u, \"status\": %s}\n",
                    jsonEscape(o.headlessPng).c_str(), o.width, o.height, ui.dl.instances().size(), renderMs,
                    jsonEscape(gpu.deviceName).c_str(), jsonEscape(font.source()).c_str(), app.selectedAppId(),
                    jsonEscape(app.status().text).c_str());
    renderer.destroy();
    gpu.destroy();
    return ok ? 0 : 3;
}

int runDumpLayout(const Options& o) {
    FontAtlas font;
    loadBestFont(font, o.font, o.paths.steamRoot);
    HudApp app(o.paths, nullptr, nullptr, false);
    app.refreshGames();
    app.waitJobs();
    if (o.selectSet) app.selectApp(o.selectApp);
    app.tick(1000.0, false);
    Ui ui(font);
    buildFrame(ui, app, UiInput{}, 1000.0, o.width, o.height);
    for (const auto& kv : ui.layout)
        std::printf("%s %.1f %.1f %.1f %.1f\n", kv.first.c_str(), kv.second.x, kv.second.y, kv.second.w, kv.second.h);
    return 0;
}

// ---------------------------------------------------------------------------------------------
// VR mode

int acquireLock(bool wait) {
    std::string dir = getenv("XDG_RUNTIME_DIR") ? getenv("XDG_RUNTIME_DIR") : "/tmp";
    std::string path = joinPath(dir, strfmt("sf_vr_hud-%u.lock", static_cast<unsigned>(getuid())));
    int fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return -2;
    while (flock(fd, LOCK_EX | (wait ? 0 : LOCK_NB)) != 0) {
        if (errno == EINTR && !gStop) continue;
        close(fd);
        return -1;
    }
    return fd;
}

int runVr(const Options& o, char** argv) {
    int lockFd = acquireLock(o.service);
    if (lockFd == -1) {
        std::fprintf(stderr, "sf_vr_hud: another instance is already running\n");
        return 0;
    }

    if (!o.noWait) {
        bool announced = false;
        while (!gStop && findProcessByComm("vrcompositor") < 0) {
            if (!announced) std::fprintf(stderr, "sf_vr_hud: waiting for SteamVR (vrcompositor)...\n");
            announced = true;
            sleep(2);
        }
        if (gStop) return 0;
        bool ldChanged = false;
        importCompositorEnvironment(&ldChanged);
        if (ldChanged && !getenv("SF_VR_HUD_REEXEC")) {
            // glibc snapshots LD_LIBRARY_PATH at startup; re-exec so vrclient's dependencies resolve like vrcompositor's.
            setenv("SF_VR_HUD_REEXEC", "1", 1);
            if (lockFd >= 0) close(lockFd);
            execv("/proc/self/exe", argv);
            std::fprintf(stderr, "sf_vr_hud: re-exec failed (%s), continuing\n", std::strerror(errno));
            lockFd = acquireLock(o.service);
        }
    }

    OpenVrRuntime vr;
    std::string err;
    if (!vr.load(o.openvrLib, err) || !vr.init(ovr::VRApplication_Overlay, err)) {
        std::fprintf(stderr, "sf_vr_hud: OpenVR init failed: %s\n", err.c_str());
        return 2;
    }

    std::string dataDir = defaultDataDir();
    (void)ensureLayersStaged(o.paths);
    std::string manifest = o.manifest.empty() ? joinPath(dataDir, "sf_vr_hud.vrmanifest") : o.manifest;
    std::string iconPath = o.iconPath.empty() ? joinPath(dataDir, "icon.png") : o.iconPath;
    ProfilesDb bootDb(o.paths.profilesJson());
    bootDb.load();
    const bool wantAutoStart = bootDb.hasAutoStart() ? bootDb.autoStart(o.autoLaunch) : o.autoLaunch;
    if (isFile(manifest) && vr.fn.AddApplicationManifest) {
        ovr::EVRApplicationError ae = vr.fn.AddApplicationManifest(realPath(manifest).c_str(), false);
        if (ae != ovr::VRApplicationError_None) std::fprintf(stderr, "sf_vr_hud: AddApplicationManifest error %d\n", ae);
        if (vr.fn.SetApplicationAutoLaunch) vr.fn.SetApplicationAutoLaunch(kAppKey, wantAutoStart);
        if (vr.fn.IdentifyApplication) vr.fn.IdentifyApplication(static_cast<uint32_t>(getpid()), kAppKey);
    }

    GpuContext gpu;
    if (!gpu.create(vr.vulkanInstanceExtensions(), [&](VkInstance inst) { return vr.outputDevice(inst); },
                    [&](VkPhysicalDevice phys) { return vr.vulkanDeviceExtensions(phys); }, err)) {
        std::fprintf(stderr, "sf_vr_hud: Vulkan init failed: %s\n", err.c_str());
        return 3;
    }
    FontAtlas font;
    loadBestFont(font, o.font, o.paths.steamRoot);
    SteamCdpClient cdp(o.cdpUrl);
    const char* noSysdEnv = std::getenv("SF_VR_HUD_NO_SYSTEMD");
    const bool allowHostIntegration = !o.noWait && (!noSysdEnv || std::strcmp(noSysdEnv, "1") != 0);
    HostServiceControlClient hostSvc;
    CurlReleaseUpdateClient curlUpdater;
    int rc = 0;
    bool wantUnload = false;
    bool wantRestartIntoUpdate = false;
    std::string updatedBinaryPath;
    {
        HudApp app(o.paths, &vr, o.noCdp ? nullptr : &cdp, true,
                   allowHostIntegration ? &hostSvc : nullptr,
                   allowHostIntegration ? &curlUpdater : nullptr);
        app.footerInfo = strfmt("%s \xC2\xB7 Vulkan \xC2\xB7 %s \xC2\xB7 %s", buildVersion(),
                                gpu.deviceName.c_str(), fontLabel(font).c_str());
        if (!renderIconPng(gpu, font, app, 256, iconPath, err))
            std::fprintf(stderr, "sf_vr_hud: icon render failed: %s\n", err.c_str());

        UiRenderer renderer;
        ovr::VROverlayHandle_t main = 0, thumb = 0;
        if (!renderer.init(gpu, o.width, o.height, font, err)) {
            std::fprintf(stderr, "sf_vr_hud: renderer init failed: %s\n", err.c_str());
            rc = 3;
        } else {
            ovr::EVROverlayError oe = vr.fn.CreateDashboardOverlay(kOverlayKey, "Upscaler", &main, &thumb);
            if (oe == ovr::VROverlayError_KeyInUse) {
                std::fprintf(stderr, "sf_vr_hud: overlay key already in use (another instance)\n");
                rc = 0;
                main = 0;
            } else if (oe != ovr::VROverlayError_None) {
                std::fprintf(stderr, "sf_vr_hud: CreateDashboardOverlay failed: %s\n", vr.overlayErrorName(oe).c_str());
                rc = 2;
                main = 0;
            }
        }
        if (main) {
            vr.setMainOverlayHandle(main);
            if (thumb && isFile(iconPath)) vr.fn.SetOverlayFromFile(thumb, iconPath.c_str());
            vr.fn.SetOverlayWidthInMeters(main, 2.0f);
            vr.fn.SetOverlayInputMethod(main, ovr::VROverlayInputMethod_Mouse);
            ovr::HmdVector2_t scale{{static_cast<float>(o.width), static_cast<float>(o.height)}};
            vr.fn.SetOverlayMouseScale(main, &scale);
            vr.fn.SetOverlayFlag(main, ovr::VROverlayFlags_SendVRSmoothScrollEvents, true);

            ovr::VRVulkanTextureData_t vkData{};
            vkData.m_pDevice = reinterpret_cast<ovr::VkDevice_T*>(gpu.device);
            vkData.m_pPhysicalDevice = reinterpret_cast<ovr::VkPhysicalDevice_T*>(gpu.phys);
            vkData.m_pInstance = reinterpret_cast<ovr::VkInstance_T*>(gpu.instance);
            vkData.m_pQueue = reinterpret_cast<ovr::VkQueue_T*>(gpu.queue);
            vkData.m_nQueueFamilyIndex = gpu.queueFamily;
            vkData.m_nWidth = o.width;
            vkData.m_nHeight = o.height;
            vkData.m_nFormat = static_cast<uint32_t>(renderer.format());
            vkData.m_nSampleCount = 1;

            Ui ui(font);
            UiInput in;
            bool wasVisible = false;
            bool dirty = true;
            double start = monoMs();

            constexpr uint32_t kPerfW = 816, kPerfH = 154;
            UiRenderer perfRenderer;
            bool perfRendererReady = false;
            ovr::VROverlayHandle_t perfOv = 0;
            bool perfShown = false;
            DrawList perfDl;
            ovr::VRVulkanTextureData_t perfVkData = vkData;
            perfVkData.m_nWidth = kPerfW;
            perfVkData.m_nHeight = kPerfH;

            auto ensurePerfOverlay = [&]() -> bool {
                if (perfOv && perfRendererReady) return true;
                if (!vr.fn.CreateOverlay || !vr.fn.SetOverlayTransformTrackedDeviceRelative) return false;
                if (!perfRendererReady) {
                    if (!perfRenderer.init(gpu, kPerfW, kPerfH, font, err)) {
                        std::fprintf(stderr, "sf_vr_hud: perf renderer init failed: %s\n", err.c_str());
                        return false;
                    }
                    perfVkData.m_nFormat = static_cast<uint32_t>(perfRenderer.format());
                    perfRendererReady = true;
                }
                if (!perfOv) {
                    ovr::EVROverlayError pe = vr.fn.CreateOverlay(kPerfOverlayKey, "SRL Perf HUD", &perfOv);
                    if (pe != ovr::VROverlayError_None) {
                        std::fprintf(stderr, "sf_vr_hud: CreateOverlay(perf) failed: %s\n", vr.overlayErrorName(pe).c_str());
                        perfOv = 0;
                        return false;
                    }
                    if (vr.fn.SetOverlayWidthInMeters) vr.fn.SetOverlayWidthInMeters(perfOv, 0.432f);
                    if (vr.fn.SetOverlayAlpha) vr.fn.SetOverlayAlpha(perfOv, 0.92f);
                    if (vr.fn.SetOverlayInputMethod) vr.fn.SetOverlayInputMethod(perfOv, ovr::VROverlayInputMethod_None);
                    if (vr.fn.SetOverlaySortOrder) vr.fn.SetOverlaySortOrder(perfOv, 200);
                    if (vr.fn.SetOverlayFlag) {
                        // Keep Perf HUD visible over SteamVR Theater (`DashboardTab`) flat games too,
                        // while never intercepting dashboard controller laser clicks!
                        vr.fn.SetOverlayFlag(perfOv, ovr::VROverlayFlags_VisibleInDashboard, true);
                        vr.fn.SetOverlayFlag(perfOv, ovr::VROverlayFlags_SortWithNonSceneOverlays, true);
                        vr.fn.SetOverlayFlag(perfOv, ovr::VROverlayFlags_HideLaserIntersection, true);
                    }
                    // Bottom-center HMD-relative placement: 1.05m forward, 0.34m below eye level (~18 deg down), tilted 18 deg up.
                    const float rad = -18.0f * 3.14159265f / 180.0f;
                    const float ca = std::cos(rad), sa = std::sin(rad);
                    ovr::HmdMatrix34_t xf{};
                    xf.m[0][0] = 1.0f; xf.m[0][1] = 0.0f; xf.m[0][2] =  0.0f; xf.m[0][3] =  0.00f;
                    xf.m[1][0] = 0.0f; xf.m[1][1] =   ca; xf.m[1][2] =   -sa; xf.m[1][3] = -0.34f;
                    xf.m[2][0] = 0.0f; xf.m[2][1] =   sa; xf.m[2][2] =    ca; xf.m[2][3] = -1.05f;
                    vr.fn.SetOverlayTransformTrackedDeviceRelative(perfOv, ovr::k_unTrackedDeviceIndex_Hmd, &xf);
                }
                return true;
            };

            auto submit = [&](double now) {
                buildFrame(ui, app, in, now, o.width, o.height);
                in.pressed = in.released = false;
                in.scroll = 0;
                if (!renderer.render(ui.dl, kClear, err)) {
                    std::fprintf(stderr, "sf_vr_hud: render failed: %s\n", err.c_str());
                    return;
                }
                vkData.m_nImage = reinterpret_cast<uint64_t>(renderer.currentImage());
                ovr::Texture_t tex{&vkData, ovr::TextureType_Vulkan, ovr::ColorSpace_Auto};
                ovr::EVROverlayError te = vr.fn.SetOverlayTexture(main, &tex);
                if (te != ovr::VROverlayError_None)
                    std::fprintf(stderr, "sf_vr_hud: SetOverlayTexture: %s\n", vr.overlayErrorName(te).c_str());
            };
            app.refreshGames();
            submit(monoMs());  // seed the panel so the first dashboard open is never blank

            bool running = true;
            while (running && !gStop && !app.shouldUnload() && !app.shouldRestartIntoUpdate()) {
                double now = monoMs();
                if (o.exitAfterMs > 0 && now - start > o.exitAfterMs) break;
                ovr::VREvent_t ev{};
                bool pendingSceneChanged = false;
                bool pendingTheaterReset = false;
                bool pendingUniverseReset = false;
                bool pendingIpdChanged = false;
                while (vr.fn.PollNextEvent(&ev, sizeof(ev))) {
                    if (ev.eventType == ovr::VREvent_Quit || ev.eventType == ovr::VREvent_DriverRequestedQuit) {
                        if (vr.fn.AcknowledgeQuit_Exiting) vr.fn.AcknowledgeQuit_Exiting();
                        running = false;
                    } else if (ev.eventType == ovr::VREvent_SceneApplicationChanged) {
                        pendingSceneChanged = true;
                    } else if (ev.eventType == ovr::VREvent_StandingZeroPoseReset ||
                               ev.eventType == ovr::VREvent_SeatedZeroPoseReset ||
                               ev.eventType == ovr::VREvent_ChaperoneUniverseHasChanged) {
                        pendingUniverseReset = true;
                        pendingTheaterReset = true;
                    } else if (ev.eventType == ovr::VREvent_IpdChanged) {
                        pendingIpdChanged = true;
                        pendingTheaterReset = true;
                    } else if (ev.eventType == ovr::VREvent_DashboardActivated ||
                               ev.eventType == ovr::VREvent_DashboardDeactivated ||
                               ev.eventType == ovr::VREvent_DashboardSectionSettingChanged) {
                        pendingTheaterReset = true;
                    }
                }
                if (running) {
                    if (pendingUniverseReset) vr.onTrackingUniverseReset();
                    if (pendingIpdChanged) vr.onIpdChanged();
                    if (pendingSceneChanged) app.onSceneChanged(now);
                    if (pendingTheaterReset) app.onTheaterReset();
                }
                bool inputChanged = false;
                while (vr.fn.PollNextOverlayEvent(main, &ev, sizeof(ev))) {
                    switch (ev.eventType) {
                        case ovr::VREvent_MouseMove:
                            in.x = ev.data.mouse.x;
                            in.y = static_cast<float>(o.height) - ev.data.mouse.y;
                            in.inside = true;
                            inputChanged = true;
                            break;
                        case ovr::VREvent_MouseButtonDown:
                            if (ev.data.mouse.button & ovr::VRMouseButton_Left) {
                                in.x = ev.data.mouse.x;
                                in.y = static_cast<float>(o.height) - ev.data.mouse.y;
                                in.inside = in.down = in.pressed = true;
                                inputChanged = true;
                            }
                            break;
                        case ovr::VREvent_MouseButtonUp:
                            if (ev.data.mouse.button & ovr::VRMouseButton_Left) {
                                in.x = ev.data.mouse.x;
                                in.y = static_cast<float>(o.height) - ev.data.mouse.y;
                                in.down = false;
                                in.released = true;
                                inputChanged = true;
                            }
                            break;
                        case ovr::VREvent_ScrollSmooth:
                            in.scroll += -ev.data.scroll.ydelta * 360.0f;
                            inputChanged = true;
                            break;
                        case ovr::VREvent_ScrollDiscrete:
                            in.scroll += -ev.data.scroll.ydelta * 64.0f;
                            inputChanged = true;
                            break;
                        case ovr::VREvent_FocusLeave:
                            in.inside = false;
                            if (in.down) {
                                in.down = false;
                                in.released = true;
                            }
                            inputChanged = true;
                            break;
                        case ovr::VREvent_Quit:
                            running = false;
                            break;
                        default: break;
                    }
                }
                bool visible = vr.fn.IsOverlayVisible(main);
                vr.setHudTabVisible(visible);
                if (!visible) {
                    if (wasVisible) {
                        app.flushLive();
                        app.onTheaterReset();
                        app.tick(now, false);
                        in = UiInput{};
                    } else {
                        app.pollBackgroundAffinity(now);
                    }
                    wasVisible = false;
                    if (app.perfOverlayEnabled()) {
                        if (ensurePerfOverlay()) {
                            if (app.tickPerfOverlay(now, !perfShown)) {
                                perfDl.clear(static_cast<float>(kPerfW), static_cast<float>(kPerfH));
                                app.drawPerfOverlay(perfDl, font, static_cast<float>(kPerfW), static_cast<float>(kPerfH));
                                if (perfRenderer.render(perfDl, Color{0, 0, 0, 0}, err)) {
                                    perfVkData.m_nImage = reinterpret_cast<uint64_t>(perfRenderer.currentImage());
                                    ovr::Texture_t ptex{&perfVkData, ovr::TextureType_Vulkan, ovr::ColorSpace_Auto};
                                    vr.fn.SetOverlayTexture(perfOv, &ptex);
                                }
                            }
                            if (!perfShown && vr.fn.ShowOverlay) {
                                vr.fn.ShowOverlay(perfOv);
                                perfShown = true;
                            }
                        }
                    } else if (perfShown && perfOv && vr.fn.HideOverlay) {
                        vr.fn.HideOverlay(perfOv);
                        perfShown = false;
                    }
                    double fastMs = app.hasActiveFlatVrs() ? 3.5 : 9.5;
                    double bgSleepMs = app.needsFastBackgroundPoll() ? std::min(o.hiddenPollMs, fastMs) : o.hiddenPollMs;
                    usleep(static_cast<useconds_t>(bgSleepMs * 1000.0));
                    continue;
                }
                if (perfShown && perfOv && vr.fn.HideOverlay) {
                    vr.fn.HideOverlay(perfOv);
                    perfShown = false;
                }
                if (!wasVisible) {
                    app.onShown(now);
                    dirty = true;
                }
                wasVisible = true;
                dirty |= app.tick(now, true);
                if (dirty || inputChanged || ui.animating()) {
                    submit(now);
                    dirty = false;
                }
                usleep(ui.animating() || in.down ? 11000 : 16000);
            }
            wantUnload = app.shouldUnload();
            wantRestartIntoUpdate = app.shouldRestartIntoUpdate();
            updatedBinaryPath = app.updatedBinaryPath();
            app.flushLive();
            if (perfOv && vr.fn.DestroyOverlay) vr.fn.DestroyOverlay(perfOv);
            if (perfRendererReady) perfRenderer.destroy();
            vr.fn.DestroyOverlay(main);
            std::fprintf(stderr, "sf_vr_hud: session ended (%llu frames rendered)\n",
                         static_cast<unsigned long long>(renderer.framesRendered()));
        }
        renderer.destroy();
    }
    // Shut down OpenVR before destroying VkDevice: vrclient caches m_pDevice from
    // SetOverlayTexture and destroys its internal VkQueryPool in VR_ShutdownInternal.
    vr.shutdown();
    gpu.destroy();
    if (lockFd >= 0) close(lockFd);
    if (wantRestartIntoUpdate && !updatedBinaryPath.empty() && isFile(updatedBinaryPath)) {
        std::fprintf(stderr, "sf_vr_hud: restarting into updated binary %s\n", updatedBinaryPath.c_str());
        execv(updatedBinaryPath.c_str(), argv);
        std::fprintf(stderr, "sf_vr_hud: execv(%s) failed: %s\n", updatedBinaryPath.c_str(), std::strerror(errno));
    }
    if (wantUnload && rc == 0) {
        rc = 42; // Matches systemd RestartPreventExitStatus=42 so Unload App stays stopped even under Restart=always
    }
    return rc;
}

int runUnregister(const Options& o) {
    if (findProcessByComm("vrcompositor") >= 0) importCompositorEnvironment(nullptr);
    OpenVrRuntime vr;
    std::string err;
    if (!vr.load(o.openvrLib, err) || !vr.init(ovr::VRApplication_Background, err)) {
        std::fprintf(stderr, "sf_vr_hud: --unregister needs a running SteamVR: %s\n", err.c_str());
        return 2;
    }
    std::string manifest = o.manifest.empty() ? joinPath(defaultDataDir(), "sf_vr_hud.vrmanifest") : o.manifest;
    if (vr.fn.SetApplicationAutoLaunch) vr.fn.SetApplicationAutoLaunch(kAppKey, false);
    int rc = 0;
    if (vr.fn.RemoveApplicationManifest) {
        ovr::EVRApplicationError e = vr.fn.RemoveApplicationManifest(realPath(manifest).c_str());
        if (e != ovr::VRApplicationError_None) {
            std::fprintf(stderr, "sf_vr_hud: RemoveApplicationManifest(%s) error %d\n", manifest.c_str(), e);
            rc = 1;
        }
    }
    vr.shutdown();
    std::printf("unregistered %s\n", kAppKey);
    return rc;
}

bool parseLiveSpec(const std::string& spec, LiveConfig& c) {
    for (const std::string& kv : split(spec, ',')) {
        size_t eq = kv.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim(kv.substr(0, eq)), v = trim(kv.substr(eq + 1));
        long iv = 0;
        double dv = 0;
        if (k == "mode") c.mode = v;
        else if (k == "compare") c.compare = v;
        else if (k == "roi" && parseInt(v, iv)) c.roi = static_cast<int>(iv);
        else if (k == "hud" && parseInt(v, iv)) c.hud = iv ? 1 : 0;
        else if (k == "scale" && parseDouble(v, dv)) c.scale = dv;
        else if (k == "render_px" && parseInt(v, iv)) c.renderPx = static_cast<int>(iv);
        else if (k == "sharpness" && parseDouble(v, dv)) c.sharpness = dv;
        else if (k == "compalgo" && (v == "calm" || v == "crisp")) c.setExtra(k, v);
        else if (k == "eyetrack" && parseInt(v, iv) && iv >= 0 && iv <= 2) c.setExtra(k, std::to_string(iv));
        else if ((k == "scenevrs" || k == "msrtss") && parseInt(v, iv) && iv >= 0 && iv <= 3) {
            c.setExtra(k, std::to_string(iv));
        } else if (k == "msaa" && parseInt(v, iv) && (iv == 1 || iv == 2 || iv == 4 || iv == 8)) {
            c.setExtra(k, std::to_string(iv));
        } else if ((k == "compfuse" || k == "zerocopy" || k == "affinity" || k == "fdm" ||
                    k == "fxaa" || k == "alphass") &&
                   parseInt(v, iv) && (iv == 0 || iv == 1)) {
            c.setExtra(k, std::to_string(iv));
        } else return false;
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    Options o;
    std::string writeIcon, writePerfPng, writeManifest, binaryPath, verifyJson;
    uint32_t iconSize = 256;
    bool dumpLayout = false, status = false, verifyAbi = false, unregister = false, restoreAllStock = false;
    bool runBugReportCli = false;
    long bugReportDurationSec = 0;
    std::string bugReportOutZip;
    bool layerBuildSet = false;
    long printLoAppid = -1;
    std::string printLoRuntime;
    long setLiveAppid = -1;
    std::string setLiveSpec;
    long verifyStockAppid = -1;
    std::string sharedDir;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "sf_vr_hud: %s needs a value\n", a.c_str());
                std::exit(64);
            }
            return argv[++i];
        };
        long v = 0;
        if (a == "-h" || a == "--help") {
            usage();
            return 0;
        } else if (a == "-V" || a == "--version") {
            std::printf("%s\n", buildVersion());
            return 0;
        } else if (a == "--service") o.service = true;
        else if (a == "--no-wait") o.noWait = true;
        else if (a == "--no-cdp") o.noCdp = true;
        else if (a == "--no-autolaunch") o.autoLaunch = false;
        else if (a == "--openvr-lib") o.openvrLib = next();
        else if (a == "--manifest") o.manifest = next();
        else if (a == "--icon") o.iconPath = next();
        else if (a == "--hidden-poll-ms" && parseInt(next(), v)) o.hiddenPollMs = static_cast<double>(v);
        else if (a == "--exit-after-ms" && parseInt(next(), v)) o.exitAfterMs = static_cast<double>(v);
        else if (a == "--steam-root") o.paths.steamRoot = next();
        else if (a == "--shared-dir") sharedDir = next();
        else if (a == "--sysfs-root") o.paths.sysfsRoot = next();
        else if (a == "--layer-build-dir") { o.paths.layerBuildDir = next(); layerBuildSet = true; }
        else if (a == "--openxr-implicit-dir") o.paths.hostOpenxrDir = next();
        else if (a == "--cdp-url") o.cdpUrl = next();
        else if (a == "--font") o.font = next();
        else if (a == "--size") {
            std::vector<std::string> wh = split(next(), 'x');
            long w = 0, h = 0;
            if (wh.size() != 2 || !parseInt(wh[0], w) || !parseInt(wh[1], h) || w < 640 || h < 400 || w > 4096 || h > 4096) {
                std::fprintf(stderr, "sf_vr_hud: --size expects WxH (min 640x400)\n");
                return 64;
            }
            o.width = static_cast<uint32_t>(w);
            o.height = static_cast<uint32_t>(h);
        } else if (a == "--headless-png") o.headlessPng = next();
        else if (a == "--select" && parseInt(next(), v)) {
            o.selectApp = static_cast<uint32_t>(v);
            o.selectSet = true;
        } else if (a == "--script") o.script = next();
        else if (a == "--use-cdp") o.useCdpHeadless = true;
        else if (a == "--dump-layout") dumpLayout = true;
        else if (a == "--write-icon") writeIcon = next();
        else if (a == "--perf-png") writePerfPng = next();
        else if (a == "--icon-size" && parseInt(next(), v)) iconSize = static_cast<uint32_t>(std::max(32L, std::min(1024L, v)));
        else if (a == "--write-manifest") writeManifest = next();
        else if (a == "--binary") binaryPath = next();
        else if (a == "--print-launch-options" && parseInt(next(), printLoAppid)) printLoRuntime = next();
        else if (a == "--set-live" && parseInt(next(), setLiveAppid)) setLiveSpec = next();
        else if (a == "--verify-stock" && parseInt(next(), verifyStockAppid) && verifyStockAppid > 0) {}
        else if (a == "--restore-all-stock") restoreAllStock = true;
        else if (a == "--bugreport") runBugReportCli = true;
        else if (a == "--bugreport-duration" && parseInt(next(), bugReportDurationSec)) {
            bugReportDurationSec = std::max(0L, std::min<long>(kBugReportMaxDurationSec, bugReportDurationSec));
        }
        else if (a == "--bugreport-out") bugReportOutZip = next();
        else if (a == "--status") status = true;
        else if (a == "--list-presets") {
            for (const Preset& p : kCuratedPresets)
                std::printf("%u %s %s %s %d %.2f %d %d %d %d\n", p.appid, p.id, p.mode, p.compare, p.roi, p.sharpness,
                            p.hud, p.renderPx, p.targetPx, p.hz);
            return 0;
        }
        else if (a == "--unregister") unregister = true;
        else if (a == "--verify-abi") {
            verifyAbi = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') verifyJson = argv[++i];
        } else {
            std::fprintf(stderr, "sf_vr_hud: unknown or invalid argument '%s' (see --help)\n", a.c_str());
            return 64;
        }
    }
    o.paths.sharedHostOverride = sharedDir;
    if (!layerBuildSet && !isDir(o.paths.layerBuildDir)) {
        std::string installedLayers = joinPath(defaultDataDir(), "layers");
        if (isDir(installedLayers)) o.paths.layerBuildDir = installedLayers;
    }

    // sigaction without SA_RESTART so a blocking flock()/sleep() in --service mode returns EINTR on stop.
    struct sigaction sa {};
    sa.sa_handler = onSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    std::signal(SIGPIPE, SIG_IGN);

    if (verifyAbi) {
        bool ok = false;
        std::string path = verifyJson.empty() ? kDefaultOpenVrApiJson : verifyJson;
        std::printf("%s", verifyAbiAgainstJson(path, ok).c_str());
        return ok ? 0 : 1;
    }
    if (verifyStockAppid > 0) {
        std::string rep;
        bool ok = verifyAppStockState(o.paths, static_cast<uint32_t>(verifyStockAppid), rep);
        std::printf("%s", rep.c_str());
        return ok ? 0 : 1;
    }
    if (runBugReportCli) {
        // Isolate CLI --bugreport staging into its own per-PID directory so it never overwrites
        // or consumes an active in-HUD `bugreport_active/` recording!
        o.paths.bugReportStagingOverride =
            joinPath(o.paths.sharedHost(), strfmt("bugreport_cli_%d", static_cast<int>(::getpid())));
        uint32_t curActive = 0, curPid = 0;
        OpenVrRuntime vr;
        bool vrConnected = false;
        if (!o.noWait && findProcessByComm("vrcompositor") >= 0) {
            importCompositorEnvironment(nullptr);
            std::string vrErr;
            if (vr.load(o.openvrLib, vrErr) && vr.init(ovr::VRApplication_Background, vrErr)) {
                vrConnected = true;
                curActive = vr.activeSceneAppId();
                curPid = vr.activeScenePid();
            }
        }
        const uint64_t startEp = static_cast<uint64_t>(std::time(nullptr));
        BugReportSessionMeta meta{};
        if (bugReportDurationSec > 0) {
            std::string stErr;
            if (!startBugReportSession(o.paths, o.selectSet ? o.selectApp : 0u, curActive, buildVersion(), meta, &stErr)) {
                if (vrConnected) vr.shutdown();
                std::fprintf(stderr, "sf_vr_hud: --bugreport failed to start staging: %s\n", stErr.c_str());
                return 2;
            }
            PrivacyScrubber sc = PrivacyScrubber::fromSteamEnvironment(o.paths);
            CompositorSample prevCs{};
            std::vector<uint32_t> seenPids;
            for (long s = 0; s < bugReportDurationSec && !gStop; ++s) {
                if (vrConnected) {
                    curActive = vr.activeSceneAppId();
                    curPid = vr.activeScenePid();
                }
                CompositorSample cs{};
                CompositorRates cr{};
                if (vrConnected && vr.sampleCompositor(cs)) {
                    cs.tMs = monoMs();
                    cr = computeRates(prevCs, cs);
                    prevCs = cs;
                }
                HwTelemetry hw = readHwTelemetry(o.paths.sysfsRoot);
                LayerTelemetry lt = readLayerTelemetry(o.paths, curActive ? curActive : o.selectApp);
                const bool freshLt = lt.valid && lt.ageSec < 3.0;
                BugReportSamplePoint pt{};
                pt.tElapsedSec = static_cast<double>(s);
                pt.wallEpoch = static_cast<uint64_t>(std::time(nullptr));
                pt.activeAppId = curActive;
                pt.activePid = curPid;
                pt.fps = cr.valid ? cr.presentFps : (freshLt ? lt.fps : 0.0);
                pt.reprojPct = (cr.valid && cr.presentFps > 0.5) ? std::min(100.0, 100.0 * cr.reprojFps / cr.presentFps) : 0.0;
                pt.drops = cr.valid ? cr.droppedTotal : cs.dropped;
                pt.appGpuMs = cr.valid ? cr.gpuMs : static_cast<double>(cs.gpuMs);
                pt.layerEndframeMs = freshLt ? lt.lastEndframeMs : 0.0;
                pt.layerMode = freshLt ? lt.mode : std::string();
                pt.vphW = hw.totalW;
                pt.gpuW = hw.gpuW;
                pt.cpuW = hw.cpuW;
                pt.npuW = hw.npuW;
                pt.gpuMhz = hw.gpuMhz;
                pt.gpuTempC = hw.gpuTempC;
                pt.fanRpm = hw.fanRpm;
                (void)appendBugReportSample(o.paths, pt);
                if (curPid > 0 && std::find(seenPids.begin(), seenPids.end(), curPid) == seenPids.end()) {
                    seenPids.push_back(curPid);
                    (void)captureBugReportProcessSnapshot(o.paths, sc, curActive, curPid);
                }
                if (s + 1 < bugReportDurationSec && !gStop) ::sleep(1);
            }
        }
        if (vrConnected) {
            curActive = vr.activeSceneAppId();
            curPid = vr.activeScenePid();
            vr.shutdown();
        }
        BugReportBuildOptions bOpts{};
        bOpts.paths = o.paths;
        bOpts.reason = "cli_snapshot";
        bOpts.appVersion = buildVersion();
        bOpts.selectedAppId = o.selectSet ? o.selectApp : 0u;
        bOpts.activeAppId = curActive;
        bOpts.activePid = curPid;
        bOpts.startedEpoch = startEp;
        bOpts.outputZipOverride = bugReportOutZip;
        BugReportResult res = finalizeBugReportZip(bOpts);
        if (!res.ok) {
            std::fprintf(stderr, "sf_vr_hud: --bugreport failed: %s\n", res.error.c_str());
            return 2;
        }
        Json out = Json::object();
        out.set("ok", Json::boolean(true));
        out.set("zip_path", Json::string(res.zipPath));
        out.set("zip_bytes", Json::number(static_cast<double>(res.zipBytes)));
        out.set("file_count", Json::number(static_cast<double>(res.fileCount)));
        out.set("duration_sec", Json::number(static_cast<double>(res.durationSec)));
        out.set("redactions", Json::number(res.scrubStats.total()));
        std::printf("%s\n", out.dump(2).c_str());
        return 0;
    }
    if (restoreAllStock) {
        OpenVrRuntime vr;
        SteamVrBridge* vrPtr = nullptr;
        if (!o.noWait && findProcessByComm("vrcompositor") >= 0) {
            importCompositorEnvironment(nullptr);
            std::string vrErr;
            if (vr.load(o.openvrLib, vrErr) && vr.init(ovr::VRApplication_Background, vrErr)) {
                vrPtr = &vr;
            }
        } else if (o.noWait && o.openvrLib != kDefaultOpenVrLib) {
            std::string vrErr;
            if (vr.load(o.openvrLib, vrErr) && vr.init(ovr::VRApplication_Background, vrErr)) {
                vrPtr = &vr;
            }
        }
        SteamCdpClient cdp(o.cdpUrl);
        std::string rep;
        bool ok = restoreAllAppsToStock(o.paths, vrPtr, o.noCdp ? nullptr : &cdp, rep);
        if (vrPtr) vr.shutdown();
        std::printf("%s", rep.c_str());
        return ok ? 0 : 1;
    }
    if (unregister) return runUnregister(o);
    if (printLoAppid >= 0) {
        GameRuntime rt = printLoRuntime == "lepton" ? GameRuntime::LeptonAndroid
                       : printLoRuntime == "openvr" ? GameRuntime::OpenVrLegacy
                       : printLoRuntime == "flat"   ? GameRuntime::FlatTheater
                                                    : GameRuntime::HostProton;
        bool defAff = (rt != GameRuntime::LeptonAndroid && rt != GameRuntime::FlatTheater);
        std::printf("%s\n", buildLaunchOptions(o.paths, static_cast<uint32_t>(printLoAppid), rt, defAff, false).c_str());
        return 0;
    }
    if (setLiveAppid >= 0) {
        LiveConfig c = readLiveConfig(o.paths, static_cast<uint32_t>(setLiveAppid));
        std::string err;
        if (!parseLiveSpec(setLiveSpec, c) || !writeLiveConfigs(o.paths, static_cast<uint32_t>(setLiveAppid), c, &err)) {
            std::fprintf(stderr, "sf_vr_hud: --set-live failed: %s\n", err.empty() ? "bad key" : err.c_str());
            return 2;
        }
        if (setLiveAppid > 0 && findProcessByComm("vrcompositor") >= 0) {
            const uint32_t appid = static_cast<uint32_t>(setLiveAppid);
            ProfilesDb db(o.paths.profilesJson());
            db.load();
            const std::string lastLo = db.lastKnownLaunchOptions(appid);
            const bool vrProfileEnabled = launchOptionsEnabled(lastLo) &&
                                          lastLo.find("SF_VR_ENABLE_FLAT_VRS=1") == std::string::npos;
            if (vrProfileEnabled) {
                importCompositorEnvironment(nullptr);
                OpenVrRuntime vr;
                std::string vrErr;
                if (vr.load(o.openvrLib, vrErr) && vr.init(ovr::VRApplication_Background, vrErr)) {
                    int lockFd = ::open((o.paths.profilesJson() + ".lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
                    if (lockFd >= 0) (void)::flock(lockFd, LOCK_EX);
                    db.load();
                    bool backupReady = db.hasStockVideo(appid);
                    if (!backupReady) {
                        int diskRes = 3024, diskHz = 90, diskSharp = 0;
                        bool hadRes = false, hadHz = false, hadSharp = false;
                        readDiskSteamVrVideo(o.paths, appid, diskRes, diskHz, &hadRes, &hadHz, &diskSharp, &hadSharp);
                        int v = 0;
                        if (vr.getAppInt(appid, "resolutionOverride", v) && v > 0) { hadRes = true; diskRes = v; }
                        if (vr.getAppInt(appid, "preferredRefreshRate", v) && v > 0) { hadHz = true; diskHz = v; }
                        if (vr.getAppInt(appid, "sharpeningOverride", v) && v > 0) { hadSharp = true; diskSharp = v; }
                        db.recordStockVideo(appid, hadRes, diskRes, hadHz, diskHz, hadSharp, diskSharp);
                        backupReady = db.save(nullptr);
                    }
                    if (lockFd >= 0) ::close(lockFd);
                    if (backupReady) {
                        bool usesFuse = (c.getExtraInt("compfuse", 0) != 0) ||
                                        (c.mode == "passthru" || c.mode == "passthru_split");
                        std::string ignored;
                        vr.setAppInt(appid, "sharpeningOverride",
                                     usesFuse ? kValveSharpeningForceOn : kValveSharpeningForceOff, ignored);
                    }
                    vr.shutdown();
                }
            }
        }
        std::printf("%s", formatLiveIni(c).c_str());
        return 0;
    }
    if (!writeManifest.empty()) {
        std::string err;
        std::string bin = binaryPath.empty() ? realPath("/proc/self/exe") : binaryPath;
        std::string icon = o.iconPath.empty() ? joinPath(defaultDataDir(), "icon.png") : o.iconPath;
        if (!writeFileAtomic(writeManifest, buildVrManifest(bin, icon), 0644, &err)) {
            std::fprintf(stderr, "sf_vr_hud: %s\n", err.c_str());
            return 2;
        }
        std::printf("%s\n", writeManifest.c_str());
        return 0;
    }
    if (!writeIcon.empty()) {
        FontAtlas font;
        loadBestFont(font, o.font, o.paths.steamRoot);
        GpuContext gpu;
        std::string err;
        HudApp app(o.paths, nullptr, nullptr, false);
        bool ok = gpu.create({}, nullptr, nullptr, err) && renderIconPng(gpu, font, app, iconSize, writeIcon, err);
        gpu.destroy();
        if (!ok) {
            std::fprintf(stderr, "sf_vr_hud: --write-icon failed: %s\n", err.c_str());
            return 3;
        }
        std::printf("%s\n", writeIcon.c_str());
        return 0;
    }
    if (!writePerfPng.empty()) {
        FontAtlas font;
        loadBestFont(font, o.font, o.paths.steamRoot);
        GpuContext gpu;
        std::string err;
        bool ok = gpu.create({}, nullptr, nullptr, err) && renderPerfPng(gpu, font, o, writePerfPng, err);
        gpu.destroy();
        if (!ok) {
            std::fprintf(stderr, "sf_vr_hud: --perf-png failed: %s\n", err.c_str());
            return 3;
        }
        std::printf("%s\n", writePerfPng.c_str());
        return 0;
    }
    if (dumpLayout) return runDumpLayout(o);
    if (status) {
        ProfilesDb db(o.paths.profilesJson());
        db.load();
        std::vector<GameInfo> found = discoverGames(o.paths, db);
        if (!o.noCdp) {
            std::vector<uint32_t> dualIds;
            for (const GameInfo& g : found)
                if (g.dualXrAndOvr) dualIds.push_back(g.appid);
            if (!dualIds.empty()) {
                SteamCdpClient cdp(o.cdpUrl);
                std::map<uint32_t, int> launchTypes;
                std::string typeErr;
                if (cdp.getPrimaryVrLaunchTypes(dualIds, launchTypes, typeErr)) {
                    for (GameInfo& g : found) {
                        auto tit = launchTypes.find(g.appid);
                        if (tit == launchTypes.end()) continue;
                        if (tit->second == 16) g.runtime = GameRuntime::HostProton;
                        else if (tit->second == 5) g.runtime = GameRuntime::OpenVrLegacy;
                    }
                }
            }
        }
        Json out = Json::object();
        out.set("version", Json::string(buildVersion()));
        out.set("release_build", Json::boolean(isReleaseBuild()));
        Json games = Json::array();
        for (const GameInfo& g : found) {
            Json j = Json::object();
            j.set("appid", Json::number(g.appid));
            j.set("name", Json::string(g.name));
            j.set("runtime", Json::string(runtimeLabel(g.runtime)));
            j.set("enabled", Json::boolean(g.enabled));
            j.set("cpu_affinity", Json::boolean(g.cpuAffinity));
            j.set("supports_boost_cfg", Json::boolean(g.supportsBoostCfg));
            j.set("game_boost", Json::boolean(g.gameBoost));
            j.set("boost_preset", Json::string(gameBoostPresetId(g.boostPreset)));
            j.set("target_px", Json::number(g.targetPx));
            j.set("hz", Json::number(g.hz));
            LiveConfig c = readLiveConfig(o.paths, g.appid);
            j.set("live", Json::string(formatLiveIni(c)));
            games.push(j);
        }
        out.set("games", games);
        LayerTelemetry lt = readLayerTelemetry(o.paths, 0);
        out.set("backend", Json::string(backendLabel(lt)));
        HwTelemetry hw = readHwTelemetry(o.paths.sysfsRoot);
        Json h = Json::object();
        auto num = [](double v) { return std::isfinite(v) ? Json::number(std::round(v * 100.0) / 100.0) : Json(); };
        h.set("total_vph_w", num(hw.totalW));
        h.set("gpu_w", num(hw.gpuW));
        h.set("cpu_w", num(hw.cpuW));
        h.set("npu_w", num(hw.npuW));
        h.set("gpu_mhz", num(hw.gpuMhz));
        h.set("gpu_temp_c", num(hw.gpuTempC));
        h.set("fan_rpm", num(hw.fanRpm));
        out.set("hardware", h);
        std::printf("%s\n", out.dump(2).c_str());
        return 0;
    }
    if (!o.headlessPng.empty()) return runHeadless(o);
    return runVr(o, argv);
}
