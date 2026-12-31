// Unit + component tests for the native HUD (no framework; run via build_hud.sh --test or run_tests.sh).
#include <arpa/inet.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "draw.h"
#include "font.h"
#include "hud_app.h"
#include "json.h"
#include "model.h"
#include "openvr_min.h"
#include "renderer.h"
#include "steam_cdp.h"
#include "ui.h"
#include "util.h"
#include "vr_runtime.h"

using namespace sfhud;

static int gFailures = 0;
static int gChecks = 0;
#define CHECK(cond)                                                                   \
    do {                                                                              \
        ++gChecks;                                                                    \
        if (!(cond)) {                                                                \
            ++gFailures;                                                              \
            std::fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
        }                                                                             \
    } while (0)
#define CHECK_EQ(a, b)                                                                                          \
    do {                                                                                                        \
        ++gChecks;                                                                                              \
        auto _va = (a);                                                                                         \
        auto _vb = (b);                                                                                         \
        if (!(_va == _vb)) {                                                                                    \
            ++gFailures;                                                                                        \
            std::fprintf(stderr, "  FAIL %s:%d: %s == %s\n", __FILE__, __LINE__, #a, #b);                       \
        }                                                                                                       \
    } while (0)
#define CHECK_NEAR(a, b, eps)                                                                                   \
    do {                                                                                                        \
        ++gChecks;                                                                                              \
        double _da = static_cast<double>(a);                                                                    \
        double _db = static_cast<double>(b);                                                                    \
        if (!(std::fabs(_da - _db) <= static_cast<double>(eps))) {                                              \
            ++gFailures;                                                                                        \
            std::fprintf(stderr, "  FAIL %s:%d: |%s - %s| <= %s (got %.6f vs %.6f)\n",                          \
                         __FILE__, __LINE__, #a, #b, #eps, _da, _db);                                           \
        }                                                                                                       \
    } while (0)

static std::vector<std::string> gTempDirs;

static std::string makeTempDir() {
    char tmpl[] = "/tmp/sf_vr_hud_test.XXXXXX";
    char* d = mkdtemp(tmpl);
    if (!d) return "/tmp";
    gTempDirs.emplace_back(d);
    return d;
}

static void put(const std::string& path, const std::string& data) { writeFileAtomic(path, data, 0644); }

static std::string slurp(const std::string& path) {
    std::string s;
    readFile(path, s);
    return s;
}

static std::string acf(uint32_t id, const std::string& name, const std::string& dir) {
    return strfmt("\"AppState\"\n{\n\t\"appid\"\t\t\"%u\"\n\t\"Universe\"\t\t\"1\"\n\t\"name\"\t\t\"%s\"\n\t\"installdir\"\t\t\"%s\"\n"
                  "\t\"UserConfig\"\n\t{\n\t\t\"name\"\t\t\"ignored\"\n\t}\n}\n",
                  id, name.c_str(), dir.c_str());
}

// Fake Steam library: Lepton APK, Proton OpenXR, OpenVR-only, skipped runtime and a missing install dir.
static HudPaths makeSteamTree(const std::string& root) {
    HudPaths p;
    p.steamRoot = root + "/Steam";
    p.layerBuildDir = root + "/build";
    p.hostOpenxrDir = root + "/openxr/implicit.d";
    std::string sa = p.steamRoot + "/steamapps";
    put(sa + "/appmanifest_885000.acf", acf(885000, "Moss Book II", "MossBookII"));
    put(sa + "/common/MossBookII/moss.apk", "apk");
    put(sa + "/appmanifest_438100.acf", acf(438100, "VRChat", "VRChat"));
    put(sa + "/common/VRChat/Engine/Binaries/ThirdParty/OpenXR/win64/openxr_loader.dll", "dll");
    put(sa + "/appmanifest_450390.acf", acf(450390, "The Lab", "The Lab"));
    put(sa + "/common/The Lab/bin/openvr_api.dll", "dll");
    put(sa + "/appmanifest_228980.acf", acf(228980, "Steamworks Common Redistributables", "Steamworks Shared"));
    put(sa + "/common/Steamworks Shared/x.txt", "x");
    put(sa + "/appmanifest_777.acf", acf(777, "Uninstalled", "Gone"));
    put(p.steamRoot + "/config/steamvr.vrsettings",
        "{\n  \"steam.app.885000\" : {\n    \"resolutionOverride\" : 3408,\n    \"preferredRefreshRate\" : 120.0\n  }\n}\n");
    setenv("OPENVR_CONFIG_PATH", (p.steamRoot + "/config").c_str(), 1);
    return p;
}

// ---------------------------------------------------------------------------------------------

static void testJson() {
    Json j;
    CHECK(Json::parse("{\"a\": [1, 2.5, \"x\\u00e9\\n\"], \"b\": {\"c\": true, \"d\": null}, \"e\": -3e2}", j));
    CHECK_EQ(j.get("a").size(), size_t(3));
    CHECK_EQ(j.get("a").at(2).asString(), std::string("x\xC3\xA9\n"));
    CHECK(j.get("b").get("c").asBool());
    CHECK(j.get("b").get("d").isNull());
    CHECK_EQ(j.get("e").asNumber(), -300.0);
    CHECK(!Json::parse("{\"a\": }", j));
    CHECK(!Json::parse("[1, 2", j));
    Json o = Json::object();
    o.set("sharpness", Json::number(0.45));
    o.set("n", Json::number(1920));
    o.set("s", Json::string("q\"t"));
    CHECK_EQ(o.dump(), std::string("{\"sharpness\":0.45,\"n\":1920,\"s\":\"q\\\"t\"}"));
    CHECK_EQ(o.dump(2), std::string("{\n  \"sharpness\": 0.45,\n  \"n\": 1920,\n  \"s\": \"q\\\"t\"\n}"));
    Json surrogate;
    CHECK(Json::parse("\"\\ud83d\\ude00\"", surrogate));
    CHECK_EQ(surrogate.asString(), std::string("\xF0\x9F\x98\x80"));
}

static void testLiveConfig() {
    LiveConfig c;
    CHECK_EQ(formatLiveIni(c),
             std::string("mode=sgsr1\ncompare=fgpu\nroi=684\nhud=0\nscale=0.7143\nrender_px=1920\nsharpness=0.45\n"));
    std::string err;
    CHECK(validateLiveConfig(c, &err));
    LiveConfig bad = c;
    bad.roi = 130;
    CHECK(!validateLiveConfig(bad, &err));
    bad = c;
    bad.mode = "dlss";
    CHECK(!validateLiveConfig(bad, &err));
    bad = c;
    bad.renderPx = 1922;
    CHECK(!validateLiveConfig(bad, &err));
    bad = c;
    bad.sharpness = 1.6;
    CHECK(!validateLiveConfig(bad, &err));
    LiveConfig p = parseLiveIni("mode=fgpu_split\ncompare=catmull\nroi=616\nhud=1\nscale=0.5\nrender_px=1728\nsharpness=0.30\nbogus=1\n");
    CHECK_EQ(p.mode, std::string("fgpu_split"));
    CHECK_EQ(p.compare, std::string("catmull"));
    CHECK_EQ(p.roi, 616);
    CHECK_EQ(p.hud, 1);
    CHECK_EQ(p.renderPx, 1728);
    CHECK(std::fabs(p.sharpness - 0.30) < 1e-9);
    CHECK_EQ(clampRoi(130), 128);
    CHECK_EQ(clampRoi(687), 684);
    CHECK_EQ(clampRoi(4000), 1536);

    std::string root = makeTempDir();
    HudPaths paths;
    paths.steamRoot = root;
    CHECK(writeLiveConfigs(paths, 885000, p, &err));
    CHECK_EQ(slurp(root + "/logs/sf-vr-openxr/live_885000.ini"), formatLiveIni(p));
    // Per-app write MUST NOT create or clobber global live.ini!
    CHECK(!fileExists(root + "/logs/sf-vr-openxr/live.ini"));
    CHECK(!fileExists(root + "/logs/sf-vr-openxr/live_885000.ini.tmp"));
    struct stat st{};
    stat((root + "/logs/sf-vr-openxr/live_885000.ini").c_str(), &st);
    CHECK_EQ(st.st_mode & 0777, 0644u);
    bool own = false;
    CHECK(readLiveConfig(paths, 885000, &own) == p);
    CHECK(own);
    readLiveConfig(paths, 1234, &own);
    CHECK(!own);

    // Verify known shim/layer keys (alphass, fxaa, eyetrack, zerocopy, uclamp, watervrs) survive HUD render_px edits
    LiveConfig ext = parseLiveIni("mode=sgsr1\ncompare=fgpu\nroi=684\nhud=0\nscale=0.5714\nrender_px=1536\nsharpness=0.45\nalphass=1\nfxaa=1\neyetrack=1\nzerocopy=1\nuclamp=960\nwatervrs=1\n");
    CHECK_EQ(ext.extra.size(), 6u);
    CHECK(writeLiveConfigs(paths, 658920, ext, &err));
    LiveConfig hudEdit = LiveConfig{};
    hudEdit.renderPx = 1728;
    CHECK(writeLiveConfigs(paths, 658920, hudEdit, &err));
    LiveConfig reloaded = readLiveConfig(paths, 658920, &own);
    CHECK_EQ(reloaded.renderPx, 1728);
    CHECK_EQ(reloaded.extra.size(), 6u);
    CHECK(formatLiveIni(reloaded).find("alphass=1\nfxaa=1\neyetrack=1\nzerocopy=1\nuclamp=960\nwatervrs=1\n") != std::string::npos);

    CHECK_EQ(kCuratedPresetCount, 10);
    for (const Preset& pr : kCuratedPresets) CHECK(!modeIsSplit(pr.mode));
    CHECK(curatedPresetsForApp(0).empty());
    CHECK(curatedPresetsForApp(438100).empty());
    CHECK_EQ(curatedPresetsForApp(658920).size(), size_t(3));
    CHECK_EQ(curatedPresetsForApp(1079800).size(), size_t(2));
    CHECK_EQ(curatedPresetsForApp(885000).size(), size_t(1));
    CHECK_EQ(curatedPresetsForApp(1003590).size(), size_t(1));
    CHECK_EQ(curatedPresetsForApp(620980).size(), size_t(3));
    CHECK_EQ(std::string(curatedPresetsForApp(620980)[0]->id), std::string("bs_perf"));
    CHECK_EQ(curatedPresetsForApp(620980)[0]->hz, 144);
    CHECK_EQ(curatedPresetsForApp(620980)[0]->msaa, 1);
    CHECK_EQ(curatedPresetsForApp(620980)[0]->renderPx, 1728);
    CHECK_EQ(curatedPresetsForApp(620980)[0]->roi, 600);
    CHECK_EQ(curatedPresetsForApp(620980)[0]->scenevrs, 2);
    CHECK(curatedPresetsForApp(620980)[0]->boostPreset == GameBoostPreset::Perf);
    CHECK_EQ(std::string(curatedPresetsForApp(620980)[1]->id), std::string("bs_bal"));
    CHECK_EQ(curatedPresetsForApp(620980)[1]->hz, 120);
    CHECK_EQ(curatedPresetsForApp(620980)[1]->msaa, 1);
    CHECK_EQ(curatedPresetsForApp(620980)[1]->renderPx, 2160);
    CHECK_EQ(curatedPresetsForApp(620980)[1]->roi, 600);
    CHECK_EQ(curatedPresetsForApp(620980)[1]->scenevrs, 2);
    CHECK(curatedPresetsForApp(620980)[1]->boostPreset == GameBoostPreset::Perf);
    CHECK_EQ(std::string(curatedPresetsForApp(620980)[2]->id), std::string("bs_qual"));
    CHECK_EQ(std::string(curatedPresetsForApp(620980)[2]->mode), std::string("crisp"));
    CHECK_EQ(curatedPresetsForApp(620980)[2]->compfuse, 0);
    CHECK_EQ(curatedPresetsForApp(620980)[2]->hz, 90);
    CHECK_EQ(curatedPresetsForApp(620980)[2]->msaa, 2);
    CHECK_EQ(curatedPresetsForApp(620980)[2]->renderPx, 2160);
    CHECK_EQ(curatedPresetsForApp(620980)[2]->targetPx, 3024);
    CHECK_EQ(curatedPresetsForApp(620980)[2]->roi, 600);
    CHECK_EQ(curatedPresetsForApp(620980)[2]->scenevrs, 2);
    CHECK(curatedPresetsForApp(620980)[2]->boostPreset == GameBoostPreset::Quality);
    CHECK_EQ(std::string(curatedPresetsForApp(1003590)[0]->id), std::string("tetris_vr_bal"));
    CHECK_EQ(std::string(curatedPresetsForApp(1003590)[0]->mode), std::string("sgsr1"));
    CHECK_EQ(curatedPresetsForApp(1003590)[0]->renderPx, 1440);
    CHECK_EQ(curatedPresetsForApp(1003590)[0]->targetPx, 2880);
    CHECK_EQ(curatedPresetsForApp(1003590)[0]->hz, 80);
    CHECK_EQ(curatedPresetsForApp(1003590)[0]->scenevrs, 2);
    CHECK_EQ(curatedPresetsForApp(885000)[0]->hz, 120);
    CHECK_EQ(curatedPresetsForApp(885000)[0]->renderPx, 1920);
    CHECK_EQ(curatedPresetsForApp(885000)[0]->targetPx, 3024);
    CHECK_EQ(std::string(curatedPresetsForApp(885000)[0]->mode), std::string("crisp"));
    CHECK_EQ(curatedPresetsForApp(1079800)[0]->hz, 120);
    CHECK_EQ(curatedPresetsForApp(1079800)[0]->fdm, 1);
    CHECK_EQ(curatedPresetsForApp(1079800)[1]->hz, 90);
    CHECK_EQ(curatedPresetsForApp(1079800)[1]->fdm, 0);

    CHECK_EQ(kCuratedFlatPresetCount, 1);
    CHECK(curatedFlatPresetsForApp(0).empty());
    CHECK(curatedFlatPresetsForApp(1544360).empty());
    CHECK_EQ(curatedFlatPresetsForApp(1003590).size(), size_t(1));
    CHECK_EQ(std::string(curatedFlatPresetsForApp(1003590)[0]->id), std::string("tetris_flat_bal"));
    CHECK_EQ(std::string(curatedFlatPresetsForApp(1003590)[0]->name), std::string("Balanced"));
    CHECK_EQ(std::string(curatedFlatPresetsForApp(1003590)[0]->flatRes), std::string("Default"));
    CHECK_EQ(curatedFlatPresetsForApp(1003590)[0]->fpsLimit, 90u);
    CHECK_EQ(curatedFlatPresetsForApp(1003590)[0]->upscale, uint8_t(SF_THEATER_UPSCALE_CALM));
    CHECK_EQ(curatedFlatPresetsForApp(1003590)[0]->sharpTier, uint8_t(1));
    CHECK_EQ(curatedFlatPresetsForApp(1003590)[0]->maxFragment, uint8_t(2));
    CHECK_NEAR(curatedFlatPresetsForApp(1003590)[0]->foveaDeg, 13.0f, 1e-4);
}

static void testDiscovery() {
    std::string root = makeTempDir();
    HudPaths p = makeSteamTree(root);
    AcfInfo a;
    CHECK(parseAcf(acf(885000, "Moss Book II", "MossBookII"), a));
    CHECK_EQ(a.appid, 885000u);
    CHECK_EQ(a.name, std::string("Moss Book II"));
    CHECK_EQ(a.installDir, std::string("MossBookII"));
    std::vector<std::string> libs = parseLibraryFolders(
        "\"libraryfolders\"\n{\n\t\"0\"\n\t{\n\t\t\"path\"\t\t\"/home/steamos/.local/share/Steam\"\n\t}\n\t\"1\"\n\t{\n\t\t\"path\"\t\t\"/run/media/sd\"\n\t}\n}\n");
    CHECK_EQ(libs.size(), size_t(2));
    CHECK_EQ(libs[1], std::string("/run/media/sd"));

    ProfilesDb db(p.profilesJson());
    std::vector<GameInfo> games = discoverGames(p, db);
    CHECK_EQ(games.size(), size_t(3));
    if (games.size() == 3) {
        CHECK_EQ(games[0].name, std::string("Moss Book II"));
        CHECK(games[0].runtime == GameRuntime::LeptonAndroid);
        CHECK_EQ(games[0].targetPx, 3408);
        CHECK_EQ(games[0].hz, 120);
        CHECK_EQ(games[1].name, std::string("The Lab"));
        CHECK(games[1].runtime == GameRuntime::OpenVrLegacy);
        CHECK(games[1].supported());
        CHECK_EQ(games[2].name, std::string("VRChat"));
        CHECK(games[2].runtime == GameRuntime::HostProton);
        CHECK_EQ(games[2].targetPx, 3024);
        CHECK_EQ(games[2].hz, 90);
    }

    // Runtime tool filtering (e.g. Proton Experimental ARM64 4427310) & dual-DLL / Managed C# runtime detection
    CHECK(isSteamRuntimeToolName("Proton Experimental (ARM64)"));
    CHECK(isSteamRuntimeToolName("Steam Linux Runtime 4.0 - Arm64"));
    CHECK(!isSteamRuntimeToolName("Pistol Whip"));

    // Managed/Unity.XR.OpenXR.dll (Blade & Sorcery 629730) must NOT falsely classify an OpenVR game as HostProton
    std::string bsDir = root + "/bs_tree";
    put(bsDir + "/BladeAndSorcery_Data/Managed/Unity.XR.OpenXR.dll", "cs");
    put(bsDir + "/BladeAndSorcery_Data/Plugins/x86_64/openvr_api.dll", "dll");
    bool dual = true;
    CHECK(detectRuntime(bsDir, &dual) == GameRuntime::OpenVrLegacy);
    CHECK(!dual);

    // UE4 shipping both ThirdParty/OpenXR/win64/openxr_loader.dll and ThirdParty/OpenVR/.../openvr_api.dll
    // defaults offline to OpenVrLegacy with dual=true (Kayak VR / The Wizards / Fisherman's Tale)
    std::string ueDualDir = root + "/ue_dual";
    put(ueDualDir + "/Engine/Binaries/ThirdParty/OpenXR/win64/openxr_loader.dll", "dll");
    put(ueDualDir + "/Engine/Binaries/ThirdParty/OpenVR/OpenVRv1_5_17/Win64/openvr_api.dll", "dll");
    CHECK(detectRuntime(ueDualDir, &dual) == GameRuntime::OpenVrLegacy);
    CHECK(dual);

    // Unity shipping UnityOpenXR.dll + openxr_loader.dll + openvr_api.dll (Hellsweeper VR) selects HostProton
    std::string hsDir = root + "/hs_dual";
    put(hsDir + "/HellsweeperVR_Data/Plugins/x86_64/UnityOpenXR.dll", "dll");
    put(hsDir + "/HellsweeperVR_Data/Plugins/x86_64/openxr_loader.dll", "dll");
    put(hsDir + "/HellsweeperVR_Data/Plugins/x86_64/openvr_api.dll", "dll");
    CHECK(detectRuntime(hsDir, &dual) == GameRuntime::HostProton);
    CHECK(dual);
}

static void testLaunchOptionsAndProfiles() {
    HudPaths p;
    CHECK_EQ(buildLaunchOptions(p, 885000, GameRuntime::LeptonAndroid),
             std::string("ENABLE_VULKAN_FDM_INJECTION_LAYER=0 LEPTON_ENV_DISABLE_VULKAN_FDM_INJECTION_LAYER=1 "
                         "LEPTON_ENV_FOVE_LEVEL=0 LEPTON_ENV_SF_VR_ENABLE_OPENXR=1 "
                         "LEPTON_ENV_SF_VR_DAEMON_SOCK=/home/steamos/.local/share/Steam/logs/sf-vr-openxr/cdsp.sock "
                         "LEPTON_ENV_SF_VR_LIVE_FILE=/home/steamos/.local/share/Steam/logs/sf-vr-openxr/live_885000.ini "
                         "LEPTON_ENV_SF_VR_TELEMETRY_FILE=/home/steamos/.local/share/Steam/logs/sf-vr-openxr/telemetry_885000.json "
                         "env -u VK_INSTANCE_LAYERS %command%"));
    CHECK_EQ(buildLaunchOptions(p, 1079800, GameRuntime::LeptonAndroid, true, false, false, SF_ENGINE_UNITY, /*enableFdm=*/true),
             std::string("ENABLE_VULKAN_FDM_INJECTION_LAYER=1 LEPTON_ENV_ENABLE_VULKAN_FDM_INJECTION_LAYER=1 "
                         "LEPTON_ENV_FDM_DEBUG=enable LEPTON_ENV_FOVE_LEVEL=med "
                         "LEPTON_ENV_SF_VR_ENABLE_OPENXR=1 "
                         "LEPTON_ENV_SF_VR_DAEMON_SOCK=/home/steamos/.local/share/Steam/logs/sf-vr-openxr/cdsp.sock "
                         "LEPTON_ENV_SF_VR_LIVE_FILE=/home/steamos/.local/share/Steam/logs/sf-vr-openxr/live_1079800.ini "
                         "LEPTON_ENV_SF_VR_TELEMETRY_FILE=/home/steamos/.local/share/Steam/logs/sf-vr-openxr/telemetry_1079800.json %command%"));
    CHECK_EQ(buildLaunchOptions(p, 438100, GameRuntime::HostProton),
             std::string("SF_VR_ENABLE_OPENXR=1 DISABLE_VULKAN_FDM_INJECTION_LAYER=1 STEAM_LAUNCH_WRAPPER_FDM=0 STEAM_LAUNCH_WRAPPER_RPO=0 "
                         "SF_VR_DAEMON_SOCK=/home/steamos/.local/share/Steam/logs/sf-vr-openxr/cdsp.sock "
                         "SF_VR_LIVE_FILE=/home/steamos/.local/share/Steam/logs/sf-vr-openxr/live_438100.ini "
                         "SF_VR_TELEMETRY_FILE=/home/steamos/.local/share/Steam/logs/sf-vr-openxr/telemetry_438100.json taskset -c 2-7 %command%"));
    CHECK_EQ(buildLaunchOptions(p, 620980, GameRuntime::HostProton, true, true, false, SF_ENGINE_UNITY, false, true),
             std::string("SF_VR_ENABLE_OPENXR=1 SF_VR_ENABLE_SCENE_VRS=1 SF_VR_ENGINE_PROFILE=unity "
                         "DISABLE_VULKAN_FDM_INJECTION_LAYER=1 STEAM_LAUNCH_WRAPPER_FDM=0 STEAM_LAUNCH_WRAPPER_RPO=0 "
                         "SF_VR_DAEMON_SOCK=/home/steamos/.local/share/Steam/logs/sf-vr-openxr/cdsp.sock "
                         "SF_VR_LIVE_FILE=/home/steamos/.local/share/Steam/logs/sf-vr-openxr/live_620980.ini "
                         "SF_VR_TELEMETRY_FILE=/home/steamos/.local/share/Steam/logs/sf-vr-openxr/telemetry_620980.json "
                         "FEX_PROFILESTATS=0 taskset -c 2-7 %command% --customSettings"));
    CHECK_EQ(buildLaunchOptions(p, 620980, GameRuntime::HostProton, true, false, false, SF_ENGINE_UNITY, false, true),
             std::string("SF_VR_ENABLE_OPENXR=1 SF_VR_ENABLE_SCENE_VRS=1 SF_VR_ENGINE_PROFILE=unity "
                         "DISABLE_VULKAN_FDM_INJECTION_LAYER=1 STEAM_LAUNCH_WRAPPER_FDM=0 STEAM_LAUNCH_WRAPPER_RPO=0 "
                         "SF_VR_DAEMON_SOCK=/home/steamos/.local/share/Steam/logs/sf-vr-openxr/cdsp.sock "
                         "SF_VR_LIVE_FILE=/home/steamos/.local/share/Steam/logs/sf-vr-openxr/live_620980.ini "
                         "SF_VR_TELEMETRY_FILE=/home/steamos/.local/share/Steam/logs/sf-vr-openxr/telemetry_620980.json "
                         "FEX_PROFILESTATS=0 taskset -c 2-7 %command%"));
    CHECK_EQ(buildLaunchOptions(p, 885000, GameRuntime::HostProton, true, false, false, SF_ENGINE_UNITY, false, true),
             std::string("SF_VR_ENABLE_OPENXR=1 SF_VR_ENABLE_SCENE_VRS=1 SF_VR_ENGINE_PROFILE=unity "
                         "DISABLE_VULKAN_FDM_INJECTION_LAYER=1 STEAM_LAUNCH_WRAPPER_FDM=0 STEAM_LAUNCH_WRAPPER_RPO=0 "
                         "SF_VR_DAEMON_SOCK=/home/steamos/.local/share/Steam/logs/sf-vr-openxr/cdsp.sock "
                         "SF_VR_LIVE_FILE=/home/steamos/.local/share/Steam/logs/sf-vr-openxr/live_885000.ini "
                         "SF_VR_TELEMETRY_FILE=/home/steamos/.local/share/Steam/logs/sf-vr-openxr/telemetry_885000.json "
                         "FEX_PROFILESTATS=0 taskset -c 2-7 %command%"));
    CHECK_EQ(buildLaunchOptions(p, 658920, GameRuntime::OpenVrLegacy),
             std::string("LD_PRELOAD=\"/home/steamos/.local/share/Steam/logs/sf-vr-openxr/libsf_vr_openvr_upscale.so${LD_PRELOAD:+:$LD_PRELOAD}\" "
                         "SF_VR_ENABLE_OPENVR=1 SF_VR_ENABLE_VK_OPT=1 SF_VR_ENGINE_PROFILE=source_dxvk9 DISABLE_VULKAN_FDM_INJECTION_LAYER=1 "
                         "STEAM_LAUNCH_WRAPPER_FDM=0 SF_VR_DAEMON_SOCK=/home/steamos/.local/share/Steam/logs/sf-vr-openxr/cdsp.sock "
                         "SF_VR_LIVE_FILE=/home/steamos/.local/share/Steam/logs/sf-vr-openxr/live_658920.ini "
                         "SF_VR_TELEMETRY_FILE=/home/steamos/.local/share/Steam/logs/sf-vr-openxr/telemetry_658920.json "
                         "FEX_PROFILESTATS=0 PROTON_CPU_TOPOLOGY=6:2,3,4,5,6,7 taskset -c 2-7 %command%"));
    // Non-Source OpenVR title (450390 The Lab): MUST NOT enable SF_VR_ENABLE_VK_OPT, source_dxvk9, or FEX_* by default!
    CHECK_EQ(buildLaunchOptions(p, 450390, GameRuntime::OpenVrLegacy),
             std::string("LD_PRELOAD=\"/home/steamos/.local/share/Steam/logs/sf-vr-openxr/libsf_vr_openvr_upscale.so${LD_PRELOAD:+:$LD_PRELOAD}\" "
                         "SF_VR_ENABLE_OPENVR=1 DISABLE_VULKAN_FDM_INJECTION_LAYER=1 "
                         "STEAM_LAUNCH_WRAPPER_FDM=0 SF_VR_DAEMON_SOCK=/home/steamos/.local/share/Steam/logs/sf-vr-openxr/cdsp.sock "
                         "SF_VR_LIVE_FILE=/home/steamos/.local/share/Steam/logs/sf-vr-openxr/live_450390.ini "
                         "SF_VR_TELEMETRY_FILE=/home/steamos/.local/share/Steam/logs/sf-vr-openxr/telemetry_450390.json PROTON_CPU_TOPOLOGY=6:2,3,4,5,6,7 taskset -c 2-7 %command%"));
    CHECK(launchOptionsEnabled(buildLaunchOptions(p, 1, GameRuntime::LeptonAndroid)));
    CHECK(launchOptionsEnabled(buildLaunchOptions(p, 658920, GameRuntime::OpenVrLegacy)));
    CHECK(launchOptionsEnabled("ENABLE_SF_VR_UPSCALE=1 %command%")); // legacy marker still recognized for clean migration
    CHECK(!launchOptionsEnabled("PROTON_LOG=1 %command%"));

    std::string root = makeTempDir();
    ProfilesDb db(root + "/toolkit_profiles.json");
    db.load();
    db.recordEnabled(885000, "PROTON_LOG=1 %command%", "ENABLE_SF_VR_UPSCALE=1 %command%");
    db.recordEnabled(885000, "ENABLE_SF_VR_UPSCALE=1 %command%", "ENABLE_SF_VR_UPSCALE=1 X %command%");
    CHECK_EQ(db.origLaunchOptions(885000), std::string("PROTON_LOG=1 %command%"));
    CHECK(db.save(nullptr));
    ProfilesDb again(root + "/toolkit_profiles.json");
    again.load();
    CHECK_EQ(again.lastKnownLaunchOptions(885000), std::string("ENABLE_SF_VR_UPSCALE=1 X %command%"));
    CHECK_EQ(again.recordDisabled(885000), std::string("PROTON_LOG=1 %command%"));
    CHECK_EQ(again.lastKnownLaunchOptions(885000), std::string("PROTON_LOG=1 %command%"));
    CHECK(!again.json().get("885000").get("enabled").asBool(true));
}

static void testStaging() {
    std::string root = makeTempDir();
    HudPaths p = makeSteamTree(root);
    put(p.layerBuildDir + "/android/libXrApiLayer_SF_vr_upscale.so", "bionic");
    put(p.layerBuildDir + "/libXrApiLayer_SF_vr_upscale.so", "glibc");
    put(p.layerBuildDir + "/libsf_vr_openvr_upscale.so", "openvr_shim");
    put(p.layerBuildDir + "/libVkLayer_SF_vr_msrtss.so", "vk_msrtss");
    put(p.layerBuildDir + "/libVkLayer_SF_vr_compositor.so", "vk_comp");
    mkdirs(p.steamRoot + "/androidarm64");
    mkdirs(p.steamRoot + "/steamapps/common/Lepton");
    StageResult r = ensureLayersStaged(p);
    CHECK(r.error.empty());
    CHECK(r.androidBionic);
    CHECK(r.hostGlibc);
    CHECK(r.openvrShim);
    CHECK(r.vulkanLayer);
    CHECK(r.compositorLayer);
    CHECK_EQ(slurp(p.steamRoot + "/androidarm64/libXrApiLayer_SF_vr_upscale.so"), std::string("bionic"));
    CHECK_EQ(slurp(p.openvrShimHost()), std::string("openvr_shim"));
    CHECK_EQ(slurp(p.vkMsrtssSoHost()), std::string("vk_msrtss"));
    CHECK_EQ(slurp(p.vkCompositorSoHost()), std::string("vk_comp"));
    Json vkM, vkCompM;
    CHECK(Json::parse(slurp(p.hostVulkanImplicitManifest()), vkM));
    CHECK_EQ(vkM.get("layer").get("library_path").asString(), p.vkMsrtssSoHost());
    CHECK(Json::parse(slurp(p.hostVulkanCompositorManifest()), vkCompM));
    CHECK_EQ(vkCompM.get("layer").get("library_path").asString(), p.vkCompositorSoHost());
    CHECK_EQ(vkCompM.get("layer").get("name").asString(), std::string("VK_LAYER_SF_vr_compositor"));
    Json lepton, host;
    CHECK(Json::parse(slurp(p.steamRoot + "/steamapps/common/Lepton/images/rootfs_overlay/vendor/etc/openxr/1/api_layers/implicit.d/"
                            "XrApiLayer_SF_vr_upscale.json"),
                      lepton));
    CHECK_EQ(lepton.get("api_layer").get("library_path").asString(), std::string("/system/lib64/libXrApiLayer_SF_vr_upscale.so"));
    CHECK(Json::parse(slurp(p.hostImplicitManifest()), host));
    CHECK_EQ(host.get("api_layer").get("library_path").asString(), realPath(p.layerBuildDir + "/libXrApiLayer_SF_vr_upscale.so"));
    CHECK_EQ(host.get("api_layer").get("enable_environment").asString(), std::string("SF_VR_ENABLE_OPENXR"));
    CHECK_EQ(vkM.get("layer").get("enable_environment").get("SF_VR_ENABLE_VK_OPT").asString(), std::string("1"));
    LiveConfig def = parseLiveIni(slurp(p.liveHost(0)));
    CHECK_EQ(def.roi, 384);
    CHECK_EQ(def.renderPx, 0);
    CHECK(startsWith(slurp(p.sharedHost() + "/launch_options.txt"), "ENABLE_VULKAN_FDM_INJECTION_LAYER=0"));
    CHECK(slurp(p.sharedHost() + "/launch_options.txt").find("env -u VK_INSTANCE_LAYERS %command%") != std::string::npos);
    struct stat st{};
    stat(p.sharedHost().c_str(), &st);
    CHECK_EQ(st.st_mode & 07777, 01777u);
}

static void testTelemetry() {
    const char* sample =
        "{\n  \"mode\": \"sgsr1\",\n  \"compare\": \"fgpu\",\n  \"roi_low_px\": 684,\n  \"sharpness\": 0.45,\n  \"hud\": false,\n"
        "  \"npu_connected\": false,\n  \"gles_direct\": true,\n  \"vk_direct\": false,\n  \"render_scale\": 0.6349,\n"
        "  \"app_eye\": [1920, 1920],\n  \"compositor_eye\": [3024, 3024],\n  \"array_size\": 1,\n  \"fps\": 119.98,\n"
        "  \"frames\": 4242,\n  \"npu_eyes\": 0,\n  \"fallback_eyes\": 8484,\n  \"last_pack_ms\": 0.000,\n  \"last_cdsp_ms\": 0.000,\n"
        "  \"last_unpack_ms\": 0.000,\n  \"last_endframe_ms\": 1.234\n}\n";
    LayerTelemetry t;
    CHECK(parseLayerTelemetry(sample, t));
    CHECK_EQ(t.appW, 1920u);
    CHECK_EQ(t.outH, 3024u);
    CHECK(std::fabs(t.fps - 119.98) < 1e-9);
    t.ageSec = 0.5;
    CHECK_EQ(backendLabel(t), std::string("Direct GLES 3.2"));
    t.glesDirect = false;
    t.vkDirect = true;
    CHECK_EQ(backendLabel(t), std::string("Direct Vulkan"));
    t.npu = true;
    t.mode = "npu";
    CHECK_EQ(backendLabel(t), std::string("Hexagon NPU"));
    t.ageSec = 30;
    CHECK_EQ(backendLabel(t), std::string("Stock"));
    CHECK_EQ(backendLabel(LayerTelemetry()), std::string("Stock"));

    std::string root = makeTempDir();
    HudPaths p;
    p.steamRoot = root;
    put(p.telemetryHost(0), sample);
    LayerTelemetry r = readLayerTelemetry(p, 885000);
    CHECK(r.valid);
    CHECK_EQ(r.source, std::string("telemetry.json"));
    put(p.telemetryHost(885000), std::string(sample).replace(std::string(sample).find("119.98"), 6, "089.50"));
    r = readLayerTelemetry(p, 885000);
    CHECK_EQ(r.source, std::string("telemetry_885000.json"));
    CHECK(std::fabs(r.fps - 89.5) < 1e-9);

    std::string sys = root + "/sysfs";
    put(sys + "/sys/class/hwmon/hwmon53/power1_input", "7250000\n");
    put(sys + "/sys/class/hwmon/hwmon52/power1_input", "2100000\n");
    put(sys + "/sys/class/hwmon/hwmon52/power2_input", "100000\n");
    put(sys + "/sys/class/hwmon/hwmon51/power1_input", "500000\n");
    put(sys + "/sys/class/hwmon/hwmon51/power2_input", "400000\n");
    put(sys + "/sys/class/hwmon/hwmon51/power3_input", "300000\n");
    put(sys + "/sys/class/hwmon/hwmon51/power4_input", "50000\n");
    put(sys + "/sys/class/devfreq/3d00000.gpu/cur_freq", "680000000\n");
    put(sys + "/sys/class/hwmon/hwmon29/temp1_input", "61500\n");
    put(sys + "/sys/class/hwmon/hwmon50/fan1_input", "3120\n");
    HwTelemetry hw = readHwTelemetry(sys);
    CHECK(std::fabs(hw.totalW - 7.25) < 1e-9);
    CHECK(std::fabs(hw.gpuW - 2.1) < 1e-9);
    CHECK(std::fabs(hw.cpuW - 1.2) < 1e-9);
    CHECK(std::fabs(hw.npuW - 0.15) < 1e-9);
    CHECK(std::isnan(hw.memW));
    CHECK_EQ(hw.gpuMhz, 680.0);
    CHECK(std::fabs(hw.gpuTempC - 61.5) < 1e-9);
    CHECK_EQ(hw.fanRpm, 3120.0);

    CompositorSample a, b;
    a.valid = b.valid = true;
    a.pid = b.pid = 7;
    a.tMs = 1000;
    b.tMs = 2000;
    a.submits = 100;
    b.submits = 220;
    a.presents = 100;
    b.presents = 225;
    a.reprojected = 5;
    b.reprojected = 9;
    a.dropped = 1;
    b.dropped = 3;
    b.gpuMs = 6.25f;
    CompositorRates rr = computeRates(a, b);
    CHECK(rr.valid);
    CHECK(std::fabs(rr.appFps - 120.0) < 1e-9);
    CHECK(std::fabs(rr.presentFps - 125.0) < 1e-9);
    CHECK(std::fabs(rr.reprojFps - 4.0) < 1e-9);
    CHECK(std::fabs(rr.droppedPerSec - 2.0) < 1e-9);
    CHECK(std::fabs(rr.gpuMs - 6.25) < 1e-6);
    b.pid = 8;
    CHECK(!computeRates(a, b).valid);
    CHECK_EQ(appIdFromAppKey("steam.app.885000"), 885000u);
    CHECK_EQ(appIdFromAppKey("system.vrdashboard"), 0u);
}

// ---- Fake Steam CEF DevTools server (HTTP /json + one WebSocket Runtime.evaluate per connection)
struct FakeCef {
    int listenFd = -1;
    int port = 0;
    std::thread thread;
    std::string stored = "PROTON_LOG=1 %command%";
    std::vector<std::string> expressions;

    void start(int connections) {
        listenFd = socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
        setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        bind(listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        socklen_t len = sizeof(addr);
        getsockname(listenFd, reinterpret_cast<sockaddr*>(&addr), &len);
        port = ntohs(addr.sin_port);
        listen(listenFd, 8);
        thread = std::thread([this, connections] {
            for (int i = 0; i < connections; ++i) serveOne();
        });
    }
    static std::string recvUntil(int fd, const std::string& marker) {
        std::string buf;
        char tmp[4096];
        while (buf.find(marker) == std::string::npos) {
            ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
            if (n <= 0) break;
            buf.append(tmp, static_cast<size_t>(n));
        }
        return buf;
    }
    void serveOne() {
        int fd = accept(listenFd, nullptr, nullptr);
        if (fd < 0) return;
        std::string req = recvUntil(fd, "\r\n\r\n");
        if (startsWith(req, "GET /json ")) {
            std::string body = strfmt("[{\"title\": \"Steam\", \"webSocketDebuggerUrl\": \"ws://127.0.0.1:%d/devtools/page/A\"},"
                                      " {\"title\": \"SharedJSContext\", \"webSocketDebuggerUrl\": \"ws://127.0.0.1:%d/devtools/page/B\"}]",
                                      port, port);
            std::string resp = strfmt("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n\r\n", body.size()) + body;
            send(fd, resp.data(), resp.size(), 0);
        } else if (req.find("/devtools/page/B") != std::string::npos) {
            std::string hs = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\r\n";
            send(fd, hs.data(), hs.size(), 0);
            std::string buf, payload;
            size_t consumed = 0;
            int opcode = 0;
            bool fin = false;
            char tmp[65536];
            while (wsDecodeFrame(buf, consumed, opcode, fin, payload) == 0) {
                ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
                if (n <= 0) break;
                buf.append(tmp, static_cast<size_t>(n));
            }
            Json msg;
            Json::parse(payload, msg);
            std::string expr = msg.get("params").get("expression").asString();
            expressions.push_back(expr);
            Json value = Json::object();
            size_t set = expr.find("SetAppLaunchOptions(885000, ");
            if (set != std::string::npos) {
                size_t start = set + std::strlen("SetAppLaunchOptions(885000, ");
                size_t end = expr.find("); await", start);
                Json lit;
                Json::parse(expr.substr(start, end - start), lit);
                stored = lit.asString();
                value.set("appid", Json::number(885000));
                value.set("name", Json::string("Moss Book II"));
                value.set("launchOptions", Json::string(stored));
            } else {
                value.set("885000", Json::string(stored));
            }
            Json inner = Json::object();
            inner.set("type", Json::string("object"));
            inner.set("value", value);
            Json res = Json::object();
            res.set("result", inner);
            Json reply = Json::object();
            reply.set("id", Json::number(1));
            reply.set("result", res);
            std::string text = reply.dump();
            // Unmasked server frame, split into a fragment + continuation to exercise reassembly.
            size_t half = text.size() / 2;
            std::string f1, f2;
            f1 += static_cast<char>(0x01);
            f2 += static_cast<char>(0x80);
            auto addLen = [](std::string& f, size_t n) {
                if (n < 126) {
                    f += static_cast<char>(n);
                } else {
                    f += static_cast<char>(126);
                    f += static_cast<char>((n >> 8) & 0xFF);
                    f += static_cast<char>(n & 0xFF);
                }
            };
            addLen(f1, half);
            f1 += text.substr(0, half);
            addLen(f2, text.size() - half);
            f2 += text.substr(half);
            std::string both = f1 + f2;
            send(fd, both.data(), both.size(), 0);
        }
        close(fd);
    }
    void stop() {
        if (thread.joinable()) thread.join();
        if (listenFd >= 0) close(listenFd);
    }
};

static void testCdp() {
    std::string host, path;
    int port = 0;
    CHECK(parseHttpUrl("http://127.0.0.1:8080/json", host, port, path));
    CHECK_EQ(host, std::string("127.0.0.1"));
    CHECK_EQ(port, 8080);
    CHECK_EQ(path, std::string("/json"));
    CHECK(parseHttpUrl("ws://127.0.0.1:8080/devtools/page/ABC", host, port, path));
    CHECK_EQ(path, std::string("/devtools/page/ABC"));
    const uint8_t b64[] = {'h', 'e', 'l', 'l', 'o'};
    CHECK_EQ(base64Encode(b64, 5), std::string("aGVsbG8="));
    int status = 0;
    std::string body;
    CHECK(splitHttpResponse("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n", status, body));
    CHECK_EQ(status, 200);
    CHECK_EQ(body, std::string("hello world"));

    const uint8_t mask[4] = {0x11, 0x22, 0x33, 0x44};
    for (size_t n : {size_t(5), size_t(200), size_t(70000)}) {
        std::string payload(n, 'x');
        payload[0] = 'A';
        std::string f = wsEncodeClientFrame(payload, mask);
        size_t consumed = 0;
        int opcode = 0;
        bool fin = false;
        std::string out;
        CHECK_EQ(wsDecodeFrame(f, consumed, opcode, fin, out), 1);
        CHECK_EQ(out, payload);
        CHECK_EQ(consumed, f.size());
        CHECK(fin);
        CHECK_EQ(opcode, 1);
        CHECK_EQ(wsDecodeFrame(f.substr(0, f.size() - 1), consumed, opcode, fin, out), 0);
    }
    CHECK(jsSetLaunchOptions(885000, "A=\"b\" %command%").find("SetAppLaunchOptions(885000, \"A=\\\"b\\\" %command%\")") !=
          std::string::npos);

    FakeCef cef;
    cef.start(4);
    SteamCdpClient client(strfmt("http://127.0.0.1:%d/json", cef.port));
    std::string out, err, verified;
    CHECK(client.get(885000, out, err));
    CHECK_EQ(out, std::string("PROTON_LOG=1 %command%"));
    CHECK(client.set(885000, "ENABLE_SF_VR_UPSCALE=1 \"q\" %command%", verified, err));
    CHECK_EQ(verified, std::string("ENABLE_SF_VR_UPSCALE=1 \"q\" %command%"));
    cef.stop();
    CHECK_EQ(cef.expressions.size(), size_t(2));
    if (!cef.expressions.empty()) CHECK(cef.expressions[0].find("RegisterForAppDetails") != std::string::npos);

    SteamCdpClient dead("http://127.0.0.1:1/json");
    CHECK(!dead.get(1, out, err));
    CHECK(!err.empty());
}

// ---- HudApp with fake bridges

struct FakeBridge : SteamVrBridge {
    std::map<std::string, int> settings;
    uint32_t active = 0;
    uint32_t launchedAppId = 0;
    bool overlayHidden = false;
    int setCalls = 0;
    bool connected() const override { return true; }
    bool setAppInt(uint32_t appid, const char* key, int value, std::string&) override {
        settings[strfmt("steam.app.%u/%s", appid, key)] = value;
        ++setCalls;
        return true;
    }
    bool getAppInt(uint32_t appid, const char* key, int& value) override {
        auto it = settings.find(strfmt("steam.app.%u/%s", appid, key));
        if (it == settings.end()) return false;
        value = it->second;
        return true;
    }
    bool removeAppKey(uint32_t appid, const char* key, std::string&) override {
        settings.erase(strfmt("steam.app.%u/%s", appid, key));
        return true;
    }
    bool theaterVisible = false;
    int theaterInvalidations = 0;
    float theaterUV[2] = {0.5f, 0.5f};
    void invalidateTheaterCalibration() override { ++theaterInvalidations; }
    uint32_t activePid = 0;
    uint32_t activeSceneAppId() override { return active; }
    uint32_t activeScenePid() override { return activePid; }
    bool sampleTheaterOverlay(uint32_t appid, TheaterOverlaySample& out) override {
        out = TheaterOverlaySample{};
        if (!theaterVisible) return false;
        out.overlayAppId = appid;
        out.overlayKey = "valve.steam.desktopgame.0";
        out.overlayVisible = true;
        out.poseValid = true;
        out.gazeValid = true;
        out.gazeGameUV[0] = theaterUV[0];
        out.gazeGameUV[1] = theaterUV[1];
        out.eyeOrigin[0] = 0.0f; out.eyeOrigin[1] = 1.2f; out.eyeOrigin[2] = 0.0f;
        float hitPt[3] = {(theaterUV[0] - 0.5f) * 3.66f, 1.2f + (0.5f - theaterUV[1]) * 2.06f, -2.0f};
        out.gazeDir[0] = hitPt[0]; out.gazeDir[1] = hitPt[1] - 1.2f; out.gazeDir[2] = -2.0f;
        sfNormalize3(out.gazeDir);
        const float rU[3] = {1.0f, 0.0f, 0.0f}, uU[3] = {0.0f, 1.0f, 0.0f};
        out.mappingValid = sfBuildAnchoredScreenBasis(
            hitPt, theaterUV[0], theaterUV[1], rU, 3.66f, uU, 2.06f,
            out.screenOrigin, out.screenAxisU, out.screenAxisV);
        return out.mappingValid;
    }
    bool launchApp(uint32_t appid, std::string&) override {
        launchedAppId = appid;
        return true;
    }
    bool autoLaunchVal = true;
    int autoLaunchCalls = 0;
    bool setAutoLaunch(bool enable, std::string&) override {
        autoLaunchVal = enable;
        ++autoLaunchCalls;
        return true;
    }
    uint32_t simPresents = 0;
    uint32_t simReprojected = 0;
    float simGpuMs = 0.0f;
    void hideDashboardOverlay() override { overlayHidden = true; }
    bool sampleCompositor(CompositorSample& s) override {
        s.valid = true;
        s.pid = 99;
        s.presents = simPresents;
        s.reprojected = simReprojected;
        s.gpuMs = simGpuMs;
        return true;
    }
    float displayHz() override { return 120.0f; }
};

struct FakeLaunchOptions : LaunchOptionsClient {
    std::map<uint32_t, std::string> opts;
    uint32_t launchedFlatAppId = 0;
    uint32_t launchedVrCefAppId = 0;
    bool failGetBatch = false;
    int setCalls = 0;
    bool getBatch(const std::vector<uint32_t>& ids, std::map<uint32_t, std::string>& out, std::string& err) override {
        if (failGetBatch) {
            err = "CEF offline";
            return false;
        }
        for (uint32_t id : ids)
            if (opts.count(id)) out[id] = opts[id];
        return true;
    }
    bool get(uint32_t id, std::string& out, std::string&) override {
        out = opts[id];
        return true;
    }
    bool set(uint32_t id, const std::string& o, std::string& verified, std::string&) override {
        ++setCalls;
        opts[id] = o;
        verified = o;
        return true;
    }
    bool launchGame(uint32_t appid, std::string&) override {
        launchedVrCefAppId = appid;
        return true;
    }
    bool launchFlatGame(uint32_t appid, std::string&) override {
        launchedFlatAppId = appid;
        return true;
    }
    std::map<uint32_t, int> vrTypes;
    std::map<uint32_t, std::string> resOverrides;
    bool getPrimaryVrLaunchTypes(const std::vector<uint32_t>& ids, std::map<uint32_t, int>& out, std::string&) override {
        for (uint32_t id : ids)
            if (vrTypes.count(id)) out[id] = vrTypes[id];
        return true;
    }
    bool getResolutionOverride(uint32_t appid, std::string& out, std::string&) override {
        out = resOverrides.count(appid) ? resOverrides[appid] : "Default";
        return true;
    }
    bool setResolutionOverride(uint32_t appid, const std::string& r, std::string& verified, std::string&) override {
        resOverrides[appid] = r;
        verified = r;
        return true;
    }
    int minimizedCount = 0;
    uint32_t lastMinimizedAppId = 0;
    bool lastMinimizedFlat = false;
    bool minimizeDashboard(uint32_t appid, bool isFlatTheater, std::string&) override {
        ++minimizedCount;
        lastMinimizedAppId = appid;
        lastMinimizedFlat = isFlatTheater;
        return true;
    }
};

static Rect findWidget(const Ui& ui, const std::string& id) {
    for (const auto& kv : ui.layout)
        if (kv.first == id) return kv.second;
    return Rect{-1, -1, 0, 0};
}

struct UiDriver {
    Ui& ui;
    HudApp& app;
    double now = 1000.0;
    UiInput in;
    void frame() {
        now += 16.0;
        app.tick(now, true);
        ui.begin(in, now, 1280, 800);
        app.build(ui);
        ui.end();
        in.pressed = in.released = false;
        in.scroll = 0;
    }
    bool click(const std::string& id) {
        frame();
        Rect r = findWidget(ui, id);
        if (r.w <= 0) return false;
        in.x = r.cx();
        in.y = r.cy();
        in.inside = true;
        frame();
        in.down = in.pressed = true;
        frame();
        in.down = false;
        in.released = true;
        frame();
        return true;
    }
};

static void testHudApp() {
    std::string root = makeTempDir();
    HudPaths p = makeSteamTree(root);
    FakeBridge vr;
    vr.active = 885000;
    FakeLaunchOptions lo;
    lo.opts[885000] = "PROTON_LOG=1 %command%";
    lo.opts[438100] = "ENABLE_SF_VR_UPSCALE=1 SF_VR_LIVE_FILE=x %command%";
    FontAtlas font;
    font.loadBuiltin();
    Ui ui(font);
    HudApp app(p, &vr, &lo, false);
    CHECK(!std::string(buildVersion()).empty());
    CHECK_EQ(app.appVersion, std::string(buildVersion()));
    UiDriver d{ui, app};
    app.onShown(d.now);
    d.frame();
    app.waitJobs();
    d.frame();
    // Header renders appVersion glyphs beneath "SRL · Upscaler" for both release tags and local timestamps
    app.appVersion.clear();
    d.frame();
    size_t instNoVer = ui.dl.instances().size();
    app.appVersion = "v0.1.0";
    d.frame();
    CHECK(ui.dl.instances().size() >= instNoVer + 6);
    app.appVersion = "local \xC2\xB7 Dec 25, 2026 02:05";
    d.frame();
    CHECK(ui.dl.instances().size() > instNoVer + 15);
    app.appVersion = buildVersion();
    CHECK_EQ(app.games().size(), size_t(3));
    CHECK_EQ(app.activeAppId(), 885000u);
    CHECK_EQ(app.selectedAppId(), 885000u);
    CHECK_EQ(app.targetPx(), 3408);
    bool vrchatEnabled = false;
    for (const GameInfo& g : app.games())
        if (g.appid == 438100) vrchatEnabled = g.enabled && g.launchOptionsKnown;
    CHECK(vrchatEnabled);

    // Curated title (885000 Synth Riders) starts with Upscaler OFF:
    // Clicking any preset, mode, resolution, refresh rate, or optimization while Upscaler is OFF
    // must mutate NOTHING and show the "Turn Upscaler ON first" toast!
    d.frame();
    CHECK(findWidget(ui, "preset.0").w > 0);
    CHECK(findWidget(ui, "preset.1").w <= 0);
    CHECK_EQ(app.matchingPreset(), -1);
    CHECK(d.click("preset.0"));
    CHECK(!fileExists(p.liveHost(885000)));
    CHECK(vr.settings.empty());
    CHECK(app.status().text.find("Enable upscale") != std::string::npos);
    CHECK(findWidget(ui, "game.enable.info").w > 0);
    CHECK(d.click("next.target.1"));
    CHECK(vr.settings.empty());
    CHECK(d.click("next.hz.0"));
    CHECK(vr.settings.empty());
    CHECK(d.click("game.fdm"));
    CHECK(!fileExists(p.liveHost(885000)));

    // Turn Upscaler ON for 885000 so settings can be configured!
    CHECK(d.click("game.enable"));
    app.waitJobs();
    d.frame();
    CHECK(launchOptionsEnabled(lo.opts[885000]));
    CHECK_EQ(vr.settings["steam.app.885000/resolutionOverride"], 3408);
    CHECK_EQ(vr.settings["steam.app.885000/preferredRefreshRate"], 120);

    CHECK(d.click("preset.0"));  // Synth Riders 120 Hz Balanced (1920 -> 3024, Crisp, ROI 384, sharp 0.45)
    app.waitJobs();
    LiveConfig live = parseLiveIni(slurp(p.liveHost(885000)));
    CHECK_EQ(live.mode, std::string("crisp"));
    CHECK_EQ(live.renderPx, 1920);
    CHECK_EQ(live.roi, 384);
    CHECK_NEAR(live.sharpness, 0.45, 1e-4);
    CHECK_EQ(vr.settings["steam.app.885000/resolutionOverride"], 3024);
    CHECK_EQ(vr.settings["steam.app.885000/preferredRefreshRate"], 120);
    CHECK_EQ(app.matchingPreset(), 0);
    // Reset 885000 live/target fixture before continuing subsequent 885000 Advanced checks
    app.setTargetPx(3408);
    LiveConfig resetLive = LiveConfig{};
    resetLive.setExtra("eyetrack", "0");
    app.setLive(resetLive, true);

    // Upscale mode is surfaced directly on the main card even on curated titles; Eye track & Eye-track debug live under Advanced.
    d.frame();
    CHECK(findWidget(ui, "live.mode.1").w > 0);
    CHECK(findWidget(ui, "live.hud").w <= 0);
    CHECK(d.click("live.advanced"));
    CHECK(app.advancedOpen());
    for (int i = 0; i < 60; ++i) d.frame();  // reveal-scroll animation
    CHECK(findWidget(ui, "live.ab.0").w <= 0);  // Historical A/B compare removed!
    CHECK(d.click("live.mode.2"));  // bRCAS (index 2)
    CHECK_EQ(parseLiveIni(slurp(p.liveHost(885000))).mode, std::string("fgpu"));
    d.frame();
    CHECK(findWidget(ui, "live.compfuse").w <= 0);  // bRCAS runs in-layer only -> 1-Pass Fuse hidden!
    CHECK(d.click("live.hud"));
    live = parseLiveIni(slurp(p.liveHost(885000)));
    CHECK_EQ(live.mode, std::string("fgpu"));
    CHECK_EQ(live.hud, 1);
    CHECK_EQ(app.matchingPreset(), -1);
    CHECK(d.click("live.mode.1"));  // Crisp (index 1)
    CHECK_EQ(parseLiveIni(slurp(p.liveHost(885000))).mode, std::string("crisp"));
    CHECK(d.click("live.mode.0"));  // SGSR 1 (index 0)
    CHECK_EQ(parseLiveIni(slurp(p.liveHost(885000))).mode, std::string("sgsr1"));
    // OpenXR (885000 LeptonAndroid) hides SGSR 2 (mode.3), Pass (mode.4), Foliage AA, Zero-copy, CPU affinity, and Boost!
    d.frame();
    CHECK(findWidget(ui, "live.mode.3").w <= 0);
    CHECK(findWidget(ui, "live.mode.4").w <= 0);
    CHECK(findWidget(ui, "live.alphagaze").w <= 0);
    CHECK(findWidget(ui, "live.zerocopy").w <= 0);
    CHECK(findWidget(ui, "game.affinity").w <= 0);
    CHECK(findWidget(ui, "game.boost.0").w <= 0);
    CHECK(findWidget(ui, "live.sharpness.info").w > 0);
    CHECK(findWidget(ui, "live.mode.info").w > 0);
    CHECK(findWidget(ui, "live.hud.info").w > 0);
    // Eye track & Eye-track debug sit side by side on the exact same horizontal lane!
    CHECK(std::fabs(findWidget(ui, "live.eyetrack").cy() - findWidget(ui, "live.hud").cy()) < 4.0f);
    CHECK(d.click("live.mode.1"));  // Crisp
    CHECK_EQ(parseLiveIni(slurp(p.liveHost(885000))).mode, std::string("crisp"));
    CHECK(d.click("live.hud"));     // Toggle Eye-track debug circle back OFF
    CHECK_EQ(parseLiveIni(slurp(p.liveHost(885000))).hud, 0);
    CHECK(d.click("live.eyetrack"));
    // Scroll down (+scroll) while Advanced is open so the grouped Display res + 1-Pass Fuse row is visible
    d.in.x = 800.0f;
    d.in.y = 500.0f;
    d.in.inside = true;
    d.in.scroll = 180.0f;
    for (int i = 0; i < 30; ++i) d.frame();
    CHECK(findWidget(ui, "live.compfuse.info").w > 0);
    CHECK(d.click("live.compfuse"));  // 1-Pass Fuse ON on Crisp -> passthru + compfuse=1 + compalgo=crisp!
    live = parseLiveIni(slurp(p.liveHost(885000)));
    CHECK_EQ(live.mode, std::string("passthru"));
    CHECK_EQ(live.getExtraStr("compalgo"), std::string("crisp"));
    CHECK_EQ(live.getExtraInt("eyetrack", 0), 1);
    CHECK_EQ(live.getExtraInt("compfuse", 0), 1);
    d.frame();
    CHECK(findWidget(ui, "live.roi").w <= 0);  // Foveal size hidden while 1-Pass Fuse uses SteamVR's lens mesh!
    CHECK(findWidget(ui, "live.hud").w > 0);   // Eye-track debug toggle stays cleanly accessible in 1-Pass Fuse too!
    // While 1-Pass Fuse (`passthru`) overrides Display res, `next.target` ignores clicks while `next.hz` stays active!
    const int prevRes885 = vr.settings["steam.app.885000/resolutionOverride"];
    CHECK(d.click("next.target.3"));
    CHECK_EQ(vr.settings["steam.app.885000/resolutionOverride"], prevRes885);
    CHECK(d.click("next.hz.3"));
    CHECK_EQ(vr.settings["steam.app.885000/preferredRefreshRate"], 120);

    CHECK(d.click("live.eyetrack"));
    CHECK(d.click("live.compfuse"));  // 1-Pass Fuse OFF -> back to 2-Pass In-Layer crisp & Display res re-enabled!
    live = parseLiveIni(slurp(p.liveHost(885000)));
    CHECK_EQ(live.mode, std::string("crisp"));
    CHECK_EQ(live.getExtraInt("eyetrack", 0), 0);
    CHECK_EQ(live.getExtraInt("compfuse", 0), 0);
    d.in.x = 800.0f;
    d.in.y = 500.0f;
    d.in.inside = true;
    d.in.scroll = -260.0f;
    for (int i = 0; i < 30; ++i) d.frame();
    CHECK(d.click("live.mode.0"));
    CHECK_EQ(parseLiveIni(slurp(p.liveHost(885000))).mode, std::string("sgsr1"));
    CHECK(d.click("live.advanced"));
    CHECK(!app.advancedOpen());
    for (int i = 0; i < 60; ++i) d.frame();

    d.frame();
    CHECK(findWidget(ui, "next.render.info").w > 0);
    CHECK(findWidget(ui, "next.target.info").w > 0);
    CHECK(findWidget(ui, "next.hz.info").w > 0);
    // 1-Pass Fuse is always visible on the exact same row as Display res even when Advanced is closed!
    CHECK(findWidget(ui, "live.compfuse").w > 0);
    CHECK(std::fabs(findWidget(ui, "live.compfuse").cy() - findWidget(ui, "next.target.0").cy()) < 4.0f);
    CHECK(findWidget(ui, "game.fdm").w > 0);
    CHECK(findWidget(ui, "game.fdm.info").w > 0);
    CHECK(findWidget(ui, "game.affinity").w <= 0);
    CHECK(findWidget(ui, "game.boost.0").w <= 0);

    // ROI hover description
    d.frame();
    Rect roiInfo = findWidget(ui, "live.roi.info");
    CHECK(roiInfo.w > 0);
    size_t drawnBefore = ui.dl.instances().size();
    d.in.x = roiInfo.cx();
    d.in.y = roiInfo.cy();
    d.in.inside = true;
    d.frame();
    CHECK(ui.dl.instances().size() > drawnBefore + 40);  // tooltip card + wrapped text drawn on hover
    d.in.x = 5;
    d.in.y = 5;
    d.frame();

    // Drag the ROI slider to its right end; the final value lands on release.
    d.frame();
    Rect roi = findWidget(ui, "live.roi");
    CHECK(roi.w > 0);
    d.in.x = roi.x + 12;
    d.in.y = roi.cy();
    d.in.inside = true;
    d.in.down = d.in.pressed = true;
    d.frame();
    for (int i = 0; i < 5; ++i) {
        d.in.x = roi.right() + 40;
        d.frame();
    }
    d.in.down = false;
    d.in.released = true;
    d.frame();
    CHECK_EQ(parseLiveIni(slurp(p.liveHost(885000))).roi, 1536);

    // Next-launch controls (kRenderPxOptions = {1440, 1536, 1600, 1728, 1920, 2160, 2496, 2880})
    CHECK(d.click("next.render.2"));
    CHECK_EQ(parseLiveIni(slurp(p.liveHost(885000))).renderPx, 1600);
    CHECK(d.click("next.render.7"));  // 2880 unlocked!
    CHECK_EQ(parseLiveIni(slurp(p.liveHost(885000))).renderPx, 2880);
    CHECK(d.click("next.render.3"));
    CHECK_EQ(parseLiveIni(slurp(p.liveHost(885000))).renderPx, 1728);
    CHECK(d.click("next.target.1"));
    CHECK_EQ(vr.settings["steam.app.885000/resolutionOverride"], 2496);
    CHECK(d.click("next.target.4"));
    CHECK_EQ(vr.settings["steam.app.885000/resolutionOverride"], 3408);
    CHECK(d.click("next.hz.0"));
    CHECK_EQ(vr.settings["steam.app.885000/preferredRefreshRate"], 72);
    CHECK(d.click("next.hz.1"));
    CHECK_EQ(vr.settings["steam.app.885000/preferredRefreshRate"], 80);
    CHECK(d.click("next.hz.4"));
    CHECK_EQ(vr.settings["steam.app.885000/preferredRefreshRate"], 144);
    CHECK(d.click("next.hz.3"));
    CHECK_EQ(vr.settings["steam.app.885000/preferredRefreshRate"], 120);

    // Verify Launch Options + profiles DB recorded original stock options when enabled,
    // and toggling Upscaler OFF restores stock Launch Options AND stock SteamVR settings!
    CHECK(launchOptionsEnabled(lo.opts[885000]));
    CHECK(lo.opts[885000].find("LEPTON_ENV_SF_VR_LIVE_FILE=" + p.liveContainer(885000)) != std::string::npos);
    CHECK(lo.opts[885000].find("env -u VK_INSTANCE_LAYERS %command%") != std::string::npos);
    ProfilesDb db(p.profilesJson());
    db.load();
    CHECK_EQ(db.origLaunchOptions(885000), std::string("PROTON_LOG=1 %command%"));
    CHECK(d.click("game.enable"));
    app.waitJobs();
    d.frame();
    CHECK_EQ(lo.opts[885000], std::string("PROTON_LOG=1 %command%"));
    CHECK_EQ(vr.settings["steam.app.885000/resolutionOverride"], 3408);
    CHECK_EQ(vr.settings["steam.app.885000/preferredRefreshRate"], 120);

    // Select an uncurated OpenVR-only title (450390):
    // - While Upscaler is OFF, clicking Mode or Display res mutates nothing and shows the toast;
    // - Enabling requires staged libsf_vr_openvr_upscale.so;
    // - Once enabled, Mode is visible directly without Advanced, Display res 3024 works, and Render size 1920 syncs scale!
    CHECK(d.click("game.450390"));
    CHECK_EQ(app.selectedAppId(), 450390u);
    CHECK(!app.advancedOpen());
    d.frame();
    CHECK(findWidget(ui, "preset.0").w <= 0);
    CHECK(findWidget(ui, "live.mode.1").w > 0);  // Mode surfaced without Advanced on uncurated titles!
    CHECK(d.click("live.mode.1"));               // Blocked while Enable upscale is OFF!
    CHECK(!fileExists(p.liveHost(450390)));
    CHECK(app.status().text.find("Enable upscale") != std::string::npos);
    CHECK(d.click("next.target.3"));             // Blocked while Enable upscale is OFF!
    CHECK(vr.settings.find("steam.app.450390/resolutionOverride") == vr.settings.end());

    CHECK(d.click("game.enable"));
    app.waitJobs();
    d.frame();
    CHECK(app.status().kind == StatusLine::Error);
    CHECK(app.status().text.find("libsf_vr_openvr_upscale.so") != std::string::npos);
    put(p.layerBuildDir + "/libsf_vr_openvr_upscale.so", "openvr_shim");
    CHECK(d.click("game.enable"));
    app.waitJobs();
    d.frame();
    CHECK(app.status().kind == StatusLine::Ok);
    CHECK(lo.opts[450390].find("LD_PRELOAD=") != std::string::npos);
    CHECK(lo.opts[450390].find("libsf_vr_openvr_upscale.so") != std::string::npos);
    CHECK(lo.opts[450390].find("taskset -c 2-7 %command%") != std::string::npos);

    // Newly enabled game inherits global defaults: render_px=1728, eyetrack=1, zerocopy=1, compfuse=1 (mode=passthru)!
    LiveConfig def450 = parseLiveIni(slurp(p.liveHost(450390)));
    CHECK_EQ(def450.renderPx, 1728);
    CHECK_EQ(def450.mode, std::string("passthru"));
    CHECK_EQ(def450.getExtraInt("eyetrack", 0), 1);
    CHECK_EQ(def450.getExtraInt("zerocopy", 0), 1);
    CHECK_EQ(def450.getExtraInt("compfuse", 0), 1);

    CHECK(d.click("live.mode.1"));               // Crisp with 1-Pass Fuse ON -> passthru + compalgo=crisp
    CHECK_EQ(parseLiveIni(slurp(p.liveHost(450390))).mode, std::string("passthru"));
    CHECK_EQ(parseLiveIni(slurp(p.liveHost(450390))).getExtraStr("compalgo"), std::string("crisp"));
    CHECK(d.click("live.compfuse"));             // Turn 1-Pass Fuse OFF -> 2-Pass crisp & Display res unlocked!
    CHECK_EQ(parseLiveIni(slurp(p.liveHost(450390))).mode, std::string("crisp"));
    CHECK(d.click("next.target.0"));
    CHECK_EQ(vr.settings["steam.app.450390/resolutionOverride"], 2160);
    CHECK(d.click("next.target.3"));             // 3024
    CHECK_EQ(vr.settings["steam.app.450390/resolutionOverride"], 3024);
    CHECK(d.click("next.render.4"));             // 1920 -> scale synced to 1920/3024 = 0.6349
    CHECK_EQ(parseLiveIni(slurp(p.liveHost(450390))).renderPx, 1920);
    CHECK_NEAR(parseLiveIni(slurp(p.liveHost(450390))).scale, 1920.0 / 3024.0, 1e-3);

    // Toggle CPU Affinity OFF -> removes taskset -c 2-7 and sets affinity=0 in live_450390.ini; ON restores both.
    CHECK(d.click("game.affinity"));
    app.waitJobs();
    d.frame();
    CHECK(lo.opts[450390].find("taskset -c 2-7") == std::string::npos);
    CHECK(slurp(p.liveHost(450390)).find("affinity=0\n") != std::string::npos);
    CHECK(d.click("game.affinity"));
    app.waitJobs();
    d.frame();
    CHECK(lo.opts[450390].find("taskset -c 2-7 %command%") != std::string::npos);
    CHECK(slurp(p.liveHost(450390)).find("affinity=1\n") != std::string::npos);

    // Add Source VR hlvr/cfg directory, refresh library, toggle Boost Config ON/OFF, and click Launch!
    std::string labCfg = p.steamRoot + "/steamapps/common/The Lab/hlvr/cfg";
    mkdirs(labCfg);
    put(labCfg + "/mobile.cfg", "mat_forceaniso 8\nr_waterdrawreflection 0\n");
    put(labCfg + "/config.cfg", "bind \"ESCAPE\" \"cancelselect\"\nmat_forceaniso \"2\"\nmuzzleflash_light \"1\"\n");
    CHECK(d.click("library.refresh"));
    app.waitJobs();
    d.frame();
    // On OpenVR + Source (450390 with hlvr/cfg), SGSR 2 (index 3), Foliage AA, and Zero-copy ARE enabled!
    CHECK(d.click("live.mode.3"));  // Surfaced right on main card!
    CHECK(d.click("live.advanced"));
    for (int i = 0; i < 60; ++i) d.frame();
    CHECK(d.click("live.alphagaze"));
    CHECK(d.click("live.zerocopy"));  // Default ON (1) -> OFF (0)
    CHECK_EQ(parseLiveIni(slurp(p.liveHost(450390))).getExtraInt("zerocopy", 1), 0);
    CHECK(d.click("live.zerocopy"));  // OFF (0) -> ON (1)
    LiveConfig ovrLive = parseLiveIni(slurp(p.liveHost(450390)));
    CHECK_EQ(ovrLive.mode, std::string("sgsr2"));
    CHECK_EQ(ovrLive.getExtraInt("alphagaze", 0), 1);
    CHECK_EQ(ovrLive.getExtraInt("zerocopy", 0), 1);
    CHECK(d.click("live.advanced"));
    for (int i = 0; i < 60; ++i) d.frame();

    // Test all 4 Boost presets: Perf (1) -> Bal (2) -> Qual (3) -> Off (0)
    CHECK(d.click("game.boost.1"));
    app.waitJobs();
    d.frame();
    CHECK(fileExists(labCfg + "/sf_vr_boost.cfg"));
    CHECK(fileExists(labCfg + "/../dxsupport_override.cfg"));
    CHECK(slurp(labCfg + "/../dxsupport_override.cfg").find("\"NoUserClipPlanes\" \"1\"") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("preset=perf") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("sv_alternateticks 0") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("sv_alternateticks 1") == std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("r_queued_post_processing 1") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("dsp_slow_cpu 1") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("mat_reducefillrate 1") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("hlvr_shared_sky_res_scale 1.5") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("r_waterdrawreflection 0") != std::string::npos);
    // Flashlight CVAR (r_shadows 1) + stock blob shadows (r_shadowrendertotexture 0) across all presets;
    // Perf disables r_dynamic 0 & muzzleflash_light 0, while Balanced & Quality keep them at 1!
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("r_shadows 1") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("r_shadowrendertotexture 0") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("r_dynamic 0") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("muzzleflash_light 0") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("r_shadows 0") == std::string::npos);

    // Build a synthetic mini VPK v1 (hl2/hl2_misc_dir.vpk) with:
    //  1) water_canals_test.vmt ($forceexpensive 1, $reflecttexture, hardcoded 2000..3000 + WaterLOD proxy)
    //  2) water_canals_cheap_test.vmt ($forcecheap 1 distant cheap water — must NOT be rewritten!)
    {
        std::string vmtBody =
            "\"Water\"\n{\n\t\"$abovewater\" 1\n"
            "\t\"$cheapwaterstartdistance\" \"2000\"\n"
            "\t\"$cheapwaterenddistance\" \"3000\"\n"
            "\t\">=dx90\"\n\t{\n"
            "\t\t\"$forceexpensive\" 1\n"
            "\t\t\"$reflecttexture\" \"_rt_WaterReflection\"\n"
            "\t}\n"
            "\t\"$refracttexture\" \"_rt_WaterRefraction\"\n"
            "\t\"$envmap\" \"env_cubemap\"\n"
            "\t\"$envmaptint\" \"[ .2 .2 .2]\"\n"
            "\t\"Proxies\"\n\t{\n"
            "\t\t\"TextureScroll\"\n\t\t{\n\t\t\t\"texturescrollvar\" \"$bumptransform\"\n\t\t}\n"
            "\t\t\"WaterLOD\"\n\t\t{\n\t\t\t\"dummy\" 0\n\t\t}\n"
            "\t}\n}\n";
        std::string cheapBody =
            "\"Water\"\n{\n\t\"$abovewater\" 1\n\t\"$forcecheap\" 1\n"
            "\t\"$refracttexture\" \"_rt_WaterRefraction\"\n}\n";
        std::string tree;
        auto pushStr = [&](const char* s) { tree.append(s, std::strlen(s) + 1); };
        auto pushU16 = [&](uint16_t v) { tree.push_back(char(v & 0xff)); tree.push_back(char((v >> 8) & 0xff)); };
        auto pushU32 = [&](uint32_t v) {
            for (int b = 0; b < 4; ++b) tree.push_back(char((v >> (b * 8)) & 0xff));
        };
        pushStr("vmt");
        pushStr("materials/nature");
        pushStr("water_canals_test");
        pushU32(0u);
        pushU16(static_cast<uint16_t>(vmtBody.size()));
        pushU16(0x7fffu);
        pushU32(0u);
        pushU32(0u);
        pushU16(0xffffu);
        tree += vmtBody;

        pushStr("water_canals_cheap_test");
        pushU32(0u);
        pushU16(static_cast<uint16_t>(cheapBody.size()));
        pushU16(0x7fffu);
        pushU32(0u);
        pushU32(0u);
        pushU16(0xffffu);
        tree += cheapBody;

        pushStr("");
        pushStr("");
        pushStr("");
        std::string vpk;
        auto hdrU32 = [&](uint32_t v) {
            for (int b = 0; b < 4; ++b) vpk.push_back(char((v >> (b * 8)) & 0xff));
        };
        hdrU32(0x55aa1234u);
        hdrU32(1u);
        hdrU32(static_cast<uint32_t>(tree.size()));
        vpk += tree;
        mkdirs(labCfg + "/../../hl2");
        put(labCfg + "/../../hl2/hl2_misc_dir.vpk", vpk);
    }

    CHECK(d.click("game.boost.2"));
    app.waitJobs();
    d.frame();
    std::string customVmt = labCfg + "/../custom/sf_vr_boost/materials/nature/water_canals_test.vmt";
    std::string cheapCustomVmt = labCfg + "/../custom/sf_vr_boost/materials/nature/water_canals_cheap_test.vmt";
    CHECK(fileExists(customVmt));
    CHECK(!fileExists(cheapCustomVmt));
    CHECK(slurp(customVmt).find("_rt_WaterReflection") == std::string::npos);
    CHECK(slurp(customVmt).find("\"$refracttexture\" \"_rt_WaterRefraction\"") != std::string::npos);
    CHECK(slurp(customVmt).find("\"$forceexpensive\" \"0\"") != std::string::npos);
    CHECK(slurp(customVmt).find("\"$cheapwaterstartdistance\" \"250.0\"") != std::string::npos);
    CHECK(slurp(customVmt).find("\"$cheapwaterenddistance\" \"600.0\"") != std::string::npos);
    CHECK(slurp(customVmt).find("\"$blurrefract\" \"0\"") != std::string::npos);
    CHECK(slurp(customVmt).find("\"2000\"") == std::string::npos);
    CHECK(slurp(customVmt).find("\"3000\"") == std::string::npos);
    CHECK(slurp(customVmt).find("\"WaterLOD\"") == std::string::npos);
    CHECK(slurp(customVmt).find("\"TextureScroll\"") != std::string::npos);
    CHECK(slurp(customVmt).find("\"$envmaptint\" \"[ .65 .65 .65]\"") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("preset=balanced") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("sv_alternateticks 0") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("sv_alternateticks 1") == std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("dsp_slow_cpu 1") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("r_fastzreject 0") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("r_threaded_renderables 1") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("r_worldlistcache 1") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("hlvr_shared_sky_res_scale 1.5") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("hlvr_skip_mirror_view 1") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("hlvr_scope_render_half_fps 1") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("hlvr_scope_texture_size 256") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("hlvr_foveation_radius1 0.42") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("r_WaterDrawRefraction 1") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("r_ForceWaterLeaf 1") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("r_cheapwaterstart 250") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("r_cheapwaterend 600") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("r_waterdrawreflection 0") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("mat_reducefillrate 0") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("r_drawdetailprops 1") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("cl_detaildist 350") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("cl_detailfade 150") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("r_shadows 1") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("r_shadowrendertotexture 0") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("r_dynamic 1") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("muzzleflash_light 1") != std::string::npos);

    CHECK(d.click("game.boost.3"));
    app.waitJobs();
    d.frame();
    CHECK(!fileExists(customVmt));
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("preset=quality") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("sv_alternateticks 0") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("sv_alternateticks 1") == std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("r_waterdrawreflection 1") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("r_ForceWaterLeaf 1") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("r_cheapwaterend 1300") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("mat_forceaniso 8") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("mat_colorcorrection 1") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("r_drawdetailprops 1") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("cl_detaildist 1200") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("cl_detailfade 400") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("r_shadows 1") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("r_shadowrendertotexture 0") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("r_dynamic 1") != std::string::npos);
    CHECK(slurp(labCfg + "/sf_vr_boost.cfg").find("muzzleflash_light 1") != std::string::npos);
    CHECK_EQ(detectGameBoostPresetOnDisk(labCfg + "/../.."), GameBoostPreset::Quality);
    CHECK(fileExists(labCfg + "/mobile.cfg.orig"));
    CHECK(fileExists(labCfg + "/.sf_vr_config_vars.orig"));
    CHECK(slurp(labCfg + "/mobile.cfg").find("exec sf_vr_boost.cfg") != std::string::npos);
    CHECK(lo.opts[450390].find("-nouserclip +exec sf_vr_boost.cfg") != std::string::npos);
    CHECK(lo.opts[450390].find("FEX_PROFILESTATS=0 PROTON_CPU_TOPOLOGY=6:2,3,4,5,6,7 taskset -c 2-7 ") != std::string::npos);
    CHECK(lo.opts[450390].find("FEX_MAXINST=") == std::string::npos);

    // Simulate Source Engine Host_WriteConfiguration() persisting FCVAR_ARCHIVE boost cvars + a new user bind on exit!
    put(labCfg + "/config.cfg",
        "bind \"ESCAPE\" \"cancelselect\"\n"
        "bind \"JOY1\" \"+use\"\n"
        "mat_forceaniso \"8\"\n"
        "hlvr_foveation_radius1 \"0.50\"\n"
        "muzzleflash_light \"1\"\n");

    // Launch directly from HUD with Affinity ON + Boost Quality ON:
    //   - Locks `game.launch` with animated spinner (`ui.animating()`) for 10 s so slow game boots can't double-fire;
    //   - Keeps HUD visible for 2 s, then auto-minimizes ONLY if still in foreground (`visible == true`).
    vr.overlayHidden = false;
    lo.minimizedCount = 0;
    CHECK(d.click("game.launch"));
    app.waitJobs();
    d.frame();
    CHECK_EQ(vr.launchedAppId, 450390u);
    CHECK(!vr.overlayHidden);
    CHECK_EQ(lo.minimizedCount, 0);
    CHECK(ui.animating());
    vr.launchedAppId = 0u;
    CHECK(d.click("game.launch"));
    app.waitJobs();
    CHECK_EQ(vr.launchedAppId, 0u);  // Ignored during 10 s post-launch lock!

    // +2.05 s while still in foreground (`visible == true`) -> auto-minimizes via both OpenVR & Steam CEF!
    d.now += 2050.0;
    d.frame();
    app.waitJobs();
    CHECK(vr.overlayHidden);
    CHECK_EQ(lo.minimizedCount, 1);
    CHECK_EQ(lo.lastMinimizedAppId, 450390u);
    CHECK(!lo.lastMinimizedFlat);

    // +7.0 s (< 10 s) -> `game.launch` remains locked; +10.2 s -> unlocks cleanly!
    d.now += 5000.0;
    d.frame();
    CHECK(d.click("game.launch"));
    app.waitJobs();
    CHECK_EQ(vr.launchedAppId, 0u);
    d.now += 3200.0;
    d.frame();

    // If user already closed HUD (`visible == false`) before +2.0 s, auto-minimize must NOT poke Dashboard!
    vr.overlayHidden = false;
    lo.minimizedCount = 0;
    CHECK(d.click("game.launch"));
    app.waitJobs();
    CHECK_EQ(vr.launchedAppId, 450390u);
    d.now += 2100.0;
    app.tick(d.now, /*visible=*/false);
    app.waitJobs();
    CHECK(!vr.overlayHidden);
    CHECK_EQ(lo.minimizedCount, 0);
    d.now += 8200.0;
    d.frame();

    // Select Boost Off (0) -> restores stock mobile.cfg & config.cfg cvars (keeping user's new JOY1 bind!)
    // and removes dxsupport_override.cfg + .sf_vr_config_vars.orig + launch suffix
    CHECK(d.click("game.boost.0"));
    app.waitJobs();
    d.frame();
    CHECK(!fileExists(labCfg + "/sf_vr_boost.cfg"));
    CHECK(!fileExists(labCfg + "/../dxsupport_override.cfg"));
    CHECK(!fileExists(labCfg + "/mobile.cfg.orig"));
    CHECK(!fileExists(labCfg + "/.sf_vr_config_vars.orig"));
    CHECK_EQ(slurp(labCfg + "/mobile.cfg"), std::string("mat_forceaniso 8\nr_waterdrawreflection 0\n"));
    CHECK(slurp(labCfg + "/config.cfg").find("bind \"JOY1\" \"+use\"") != std::string::npos);
    CHECK(slurp(labCfg + "/config.cfg").find("mat_forceaniso \"2\"") != std::string::npos);
    CHECK(slurp(labCfg + "/config.cfg").find("hlvr_foveation_radius1") == std::string::npos);
    CHECK(slurp(labCfg + "/config.cfg").find("muzzleflash_light \"1\"") != std::string::npos);
    CHECK(lo.opts[450390].find("+exec sf_vr_boost.cfg") == std::string::npos);
    CHECK(lo.opts[450390].find("-nouserclip") == std::string::npos);

    // Turning Boost Balanced ON and then toggling Upscaler OFF must ALSO completely remove sf_vr_boost.cfg & hooks!
    CHECK(d.click("game.boost.2"));
    app.waitJobs();
    d.frame();
    CHECK(fileExists(labCfg + "/sf_vr_boost.cfg"));
    CHECK(d.click("game.enable"));  // Upscaler OFF!
    app.waitJobs();
    d.frame();
    CHECK(!fileExists(labCfg + "/sf_vr_boost.cfg"));
    CHECK(!fileExists(labCfg + "/../dxsupport_override.cfg"));
    CHECK(verifySourceInstallDirStock(labCfg + "/../..").empty());

    // User-authored dxsupport_override.cfg (without sf_vr_hud marker) must never be overwritten or deleted
    put(labCfg + "/../dxsupport_override.cfg", "// custom user file\n\"dxsupport_override\" {}\n");
    CHECK(applyGameBoostPreset(labCfg + "/../..", GameBoostPreset::Balanced));
    CHECK_EQ(slurp(labCfg + "/../dxsupport_override.cfg"), std::string("// custom user file\n\"dxsupport_override\" {}\n"));
    CHECK(applyGameBoostPreset(labCfg + "/../..", GameBoostPreset::Off));
    CHECK_EQ(slurp(labCfg + "/../dxsupport_override.cfg"), std::string("// custom user file\n\"dxsupport_override\" {}\n"));
    unlink((labCfg + "/../dxsupport_override.cfg").c_str());

    // Verify Snapdragon 8 Gen 3 thread-affinity planner keeps heavy workers across shared 3.15 GHz fastPool
    // (minus active softapCore) so CFS dodges SCHED_RR XRServiceLoopTh on CPU 2-3 while ignoring idle softapmanager
    {
        auto mkStat = [](int tid, const char* comm, uint64_t ut, uint64_t st, int psr) {
            std::string s = strfmt("%d (%s) R 1 1 1 0 -1 0 0 0 0 0 %llu %llu", tid, comm,
                                   static_cast<unsigned long long>(ut), static_cast<unsigned long long>(st));
            for (int i = 16; i <= 38; ++i) s += " 0";
            s += strfmt(" %d 0 0 0\n", psr);
            return s;
        };
        std::string fproc = root + "/fakeproc";
        put(fproc + "/1631/comm", "Main\n");
        put(fproc + "/1631/cmdline", "/usr/bin/softapmanager\0");
        put(fproc + "/1631/task/1678/stat", mkStat(1678, "Main", 9000, 500, 4));
        put(fproc + "/5000/task/5000/stat", mkStat(5000, "hl2.exe", 5000, 200, 7));
        put(fproc + "/5000/task/5002/stat", mkStat(5002, "hl2.exe", 3500, 100, 7));
        put(fproc + "/5000/task/5003/stat", mkStat(5003, "dxvk-cs", 2400, 100, 5));
        put(fproc + "/5000/task/5004/stat", mkStat(5004, "dxvk-submit", 400, 50, 5));
        put(fproc + "/5000/task/5005/stat", mkStat(5005, "wine_dsound", 120, 20, 5));
        put(fproc + "/5000/task/5006/stat", mkStat(5006, "Job.Worker 0", 1800, 100, 5));
        put(fproc + "/5000/task/5007/stat", mkStat(5007, "UnityGfxDeviceW", 900, 50, 6));
        put(fproc + "/5000/task/5008/stat", mkStat(5008, "Foreground Work", 700, 40, 5));  // 15-char Linux TASK_COMM_LEN truncation
        auto planOn = computeThreadAffinityPlan(5000, true, fproc);
        CHECK(planOn[5000] == std::vector<int>({7}));
        CHECK(planOn[5002] == std::vector<int>({2, 3}));        // RenderWorker on 3.15 GHz fastPool minus active softapCore(4)
        CHECK(planOn[5003] == std::vector<int>({2, 3, 5, 6}));  // dxvk-cs spans renderPool so it escapes SLAM + RenderWorker contention
        CHECK(planOn[5004] == std::vector<int>({2, 3, 5, 6}));  // dxvk-submit across A720 renderPool minus softapCore(4)
        CHECK(planOn[5005] == std::vector<int>({5, 6}));
        CHECK(planOn[5006] == std::vector<int>({2, 3, 5, 6}));  // Unity Burst Job.Worker spans A720 renderPool!
        CHECK(planOn[5007] == std::vector<int>({2, 3, 5, 6}));  // Secondary UnityGfxDeviceW spans A720 renderPool!
        CHECK(planOn[5008] == std::vector<int>({2, 3, 5, 6}));  // UE5 Foreground Work (15-char comm) spans A720 renderPool!
        auto planOff = computeThreadAffinityPlan(5000, false, fproc);
        CHECK_EQ(planOff[5000].size(), size_t(8));

        // Idle softapmanager (<50 ticks) must NOT evict any core from the full {2, 3, 4} 3.15 GHz pool!
        put(fproc + "/1631/task/1678/stat", mkStat(1678, "Main", 10, 5, 2));
        auto planIdleSoftap = computeThreadAffinityPlan(5000, true, fproc);
        CHECK(planIdleSoftap[5002] == std::vector<int>({2, 3, 4}));
        CHECK(planIdleSoftap[5003] == std::vector<int>({2, 3, 4, 5, 6}));
    }

    CHECK(d.click("game.0"));
    CHECK_EQ(app.selectedAppId(), 0u);
    d.frame();
    CHECK(findWidget(ui, "preset.0").w <= 0);  // no global dummy presets on All games
    CHECK_EQ(app.matchingPreset(), -1);

    // Add curated Pistol Whip (1079800) APK and verify 120 Hz Performance (fdm=1) <-> 90 Hz Balanced (fdm=0) switching.
    put(p.steamRoot + "/steamapps/appmanifest_1079800.acf", acf(1079800, "Pistol Whip", "Pistol Whip"));
    put(p.steamRoot + "/steamapps/common/Pistol Whip/Pistol Whip.apk", "apk");
    lo.opts[1079800] = "ENABLE_VULKAN_FDM_INJECTION_LAYER=0 LEPTON_ENV_SF_VR_ENABLE_OPENXR=1 %command%";
    CHECK(d.click("library.refresh"));
    app.waitJobs();
    d.frame();
    app.selectApp(1079800);
    d.frame();
    CHECK(findWidget(ui, "preset.0").w > 0);
    CHECK(findWidget(ui, "preset.1").w > 0);
    CHECK(findWidget(ui, "preset.2").w <= 0);
    CHECK(d.click("preset.0"));  // 120 Hz Performance: 1-Pass Passthru + Comp Fuse Crisp + Hardware FDM
    app.waitJobs();
    LiveConfig pwPerf = parseLiveIni(slurp(p.liveHost(1079800)));
    CHECK_EQ(pwPerf.mode, std::string("passthru"));
    CHECK_EQ(pwPerf.renderPx, 1728);
    CHECK_EQ(pwPerf.getExtraInt("compfuse", 0), 1);
    CHECK_EQ(pwPerf.getExtraStr("compalgo"), std::string("crisp"));
    CHECK_EQ(pwPerf.getExtraInt("fdm", 0), 1);
    CHECK_EQ(vr.settings["steam.app.1079800/resolutionOverride"], 2880);
    CHECK_EQ(vr.settings["steam.app.1079800/preferredRefreshRate"], 120);
    CHECK_EQ(vr.settings["steam.app.1079800/sharpeningOverride"], kValveSharpeningForceOn);
    CHECK(lo.opts[1079800].find("LEPTON_ENV_FDM_DEBUG=enable LEPTON_ENV_FOVE_LEVEL=med") != std::string::npos);
    CHECK_EQ(app.matchingPreset(), 0);

    CHECK(d.click("preset.1"));  // 90 Hz Balanced: In-Layer Crisp, fdm=0 -> Valve built-in SGSR forced OFF (2)!
    app.waitJobs();
    LiveConfig pwBal = parseLiveIni(slurp(p.liveHost(1079800)));
    CHECK_EQ(pwBal.mode, std::string("crisp"));
    CHECK_EQ(pwBal.renderPx, 1728);
    CHECK_EQ(pwBal.getExtraInt("compfuse", 1), 0);
    CHECK_EQ(pwBal.getExtraInt("fdm", 1), 0);
    CHECK_EQ(vr.settings["steam.app.1079800/resolutionOverride"], 3024);
    CHECK_EQ(vr.settings["steam.app.1079800/preferredRefreshRate"], 90);
    CHECK_EQ(vr.settings["steam.app.1079800/sharpeningOverride"], kValveSharpeningForceOff);
    CHECK(lo.opts[1079800].find("LEPTON_ENV_DISABLE_VULKAN_FDM_INJECTION_LAYER=1") != std::string::npos);
    CHECK_EQ(app.matchingPreset(), 1);

    // Toggling SRL OFF restores original stock sharpeningOverride (unset) alongside res/Hz
    CHECK(d.click("game.enable"));
    app.waitJobs();
    CHECK(vr.settings.find("steam.app.1079800/sharpeningOverride") == vr.settings.end());
    CHECK(d.click("game.enable"));
    app.waitJobs();
    CHECK_EQ(vr.settings["steam.app.1079800/sharpeningOverride"], kValveSharpeningForceOff);

    // In-game Perf HUD toggle + 4 Hz rolling graph rendering + persistence in ProfilesDb
    CHECK(!app.perfOverlayEnabled());
    CHECK(findWidget(ui, "header.perfhud.info").w > 0);
    CHECK(d.click("header.perfhud"));
    CHECK(app.perfOverlayEnabled());
    {
        ProfilesDb reloadedDb(p.profilesJson());
        reloadedDb.load();
        CHECK(reloadedDb.perfOverlay(false));
    }
    CHECK(app.tickPerfOverlay(5000.0, true));
    CHECK(!app.tickPerfOverlay(5250.0, false));  // rate-limited to 500 ms (2 Hz)
    CHECK(app.tickPerfOverlay(5550.0, false));
    {
        DrawList pdl;
        pdl.clear(680.0f, 128.0f);
        app.drawPerfOverlay(pdl, font, 680.0f, 128.0f);
        CHECK(pdl.instances().size() > 15u);
    }
    CHECK(d.click("header.perfhud"));
    CHECK(!app.perfOverlayEnabled());

    // Widget ids recorded for --dump-layout / integration tests
    d.frame();
    CHECK(findWidget(ui, "library.refresh").w > 0);
    for (const auto& kv : ui.layout) {
        CHECK(kv.second.x >= 0 && kv.second.y >= 0);
        CHECK(kv.second.right() <= 1280.5f && kv.second.bottom() <= 800.5f);
    }
}

static void testReviewRegressions() {
    std::string root = makeTempDir();
    HudPaths p = makeSteamTree(root);
    FakeBridge vr;
    FakeLaunchOptions lo;
    lo.opts[885000] = "PROTON_LOG=1 %command%";
    HudApp app(p, &vr, &lo, false);
    app.refreshGames();
    app.waitJobs();
    app.selectApp(885000);

    // Staging failure must abort the enable (no Launch Options pointing at a missing layer).
    put(p.layerBuildDir + "/android/libXrApiLayer_SF_vr_upscale.so", "bionic");
    mkdirs(p.steamRoot + "/androidarm64");
    chmod((p.steamRoot + "/androidarm64").c_str(), 0555);
    app.setEnabled(true);
    app.waitJobs();
    chmod((p.steamRoot + "/androidarm64").c_str(), 0755);
    if (geteuid() != 0) {
        CHECK(app.status().kind == StatusLine::Error);
        CHECK(app.status().text.find("layer staging") != std::string::npos);
        CHECK_EQ(lo.opts[885000], std::string("PROTON_LOG=1 %command%"));
    }

    // Enable 885000 now that androidarm64 is writable so live-config throttle can be tested
    app.setEnabled(true);
    app.waitJobs();

    // A throttled (mid-drag) live change is persisted by flushLive() on hide / shutdown.
    app.tick(10000.0, false);
    LiveConfig c = app.live();
    c.roi = 512;
    app.setLive(c, true);
    c.roi = 768;
    app.setLive(c, false);  // within the 120 ms throttle window -> stays dirty
    CHECK_EQ(parseLiveIni(slurp(p.liveHost(885000))).roi, 512);
    app.flushLive();
    CHECK_EQ(parseLiveIni(slurp(p.liveHost(885000))).roi, 768);

    // Hidden 90-100 Hz gaze broker eligibility + Compositor-Fused Crisp lease check (even before discoverGames runs!)
    {
        ProfilesDb pdb(p.profilesJson());
        pdb.load();
        pdb.recordEnabled(885000, "", "LEPTON_ENV_SF_VR_ENABLE_OPENXR=1 %command%");
        CHECK(pdb.save(nullptr));
        put(p.liveHost(885000), "mode=passthru\ncompare=catmull\nroi=448\nhud=0\nscale=0.5714\nrender_px=1728\nsharpness=0.65\neyetrack=1\ncompfuse=1\ncompalgo=crisp\n");

        FakeBridge vr2;
        vr2.active = 885000;
        HudApp bgApp(p, &vr2, &lo, false);
        CHECK(!bgApp.needsFastBackgroundPoll());
        bgApp.pollBackgroundAffinity(20000.0);
        CHECK(bgApp.needsFastBackgroundPoll()); // Active OpenXR + eyetrack=1 triggers 10ms hidden poll!
        CHECK(fileExists(p.gazeBrokerHost()));
        std::string leaseRaw = slurp(p.compositorLeaseHost());
        CHECK_EQ(leaseRaw.size(), sizeof(SfCompositorLeasePacket));
        if (leaseRaw.size() == sizeof(SfCompositorLeasePacket)) {
            SfCompositorLeasePacket lpkt = {};
            std::memcpy(&lpkt, leaseRaw.data(), sizeof(lpkt));
            CHECK_EQ(lpkt.compAlgo, uint8_t(SF_COMP_ALGO_CRISP));
            CHECK_EQ(lpkt.isPassthru, uint8_t(1));
        }
        // When scene exits, fast poll immediately turns OFF so hidden HUD returns to 250ms 0.00% CPU sleep!
        vr2.active = 0;
        bgApp.pollBackgroundAffinity(20500.0);
        CHECK(!bgApp.needsFastBackgroundPoll());
    }
}

static void testScrollAndDrag() {
    std::string root = makeTempDir();
    HudPaths p = makeSteamTree(root);
    for (uint32_t i = 0; i < 20; ++i) {
        uint32_t id = 900000 + i;
        put(strfmt("%s/steamapps/appmanifest_%u.acf", p.steamRoot.c_str(), id), acf(id, strfmt("Game %02u", i), strfmt("G%u", i)));
        put(strfmt("%s/steamapps/common/G%u/game.apk", p.steamRoot.c_str(), i), "apk");
    }
    FontAtlas font;
    font.loadBuiltin();
    Ui ui(font);
    HudApp app(p, nullptr, nullptr, false);
    UiDriver d{ui, app};
    app.refreshGames();
    app.waitJobs();
    d.frame();
    CHECK_EQ(app.games().size(), size_t(23));
    Rect first = findWidget(ui, "game.0");
    // Drag-scroll the library: press on a row and move up 200 px; no row may be clicked.
    d.in.x = first.cx();
    d.in.y = first.cy() + 120;
    d.in.inside = true;
    d.in.down = d.in.pressed = true;
    d.frame();
    for (int i = 1; i <= 10; ++i) {
        d.in.y -= 20;
        d.frame();
    }
    d.in.down = false;
    d.in.released = true;
    d.frame();
    CHECK_EQ(app.selectedAppId(), 0u);
    for (int i = 0; i < 40; ++i) d.frame();
    Rect after = findWidget(ui, "game.0");
    CHECK(after.w <= 0 || after.h < first.h);  // scrolled out (or clipped)
    // Wheel scroll back to top (pointer over the list)
    d.in.y = first.cy() + 200;
    d.in.scroll = -5000;
    d.frame();
    for (int i = 0; i < 60; ++i) d.frame();
    CHECK(findWidget(ui, "game.0").h >= first.h - 0.5f);
}

static void testFontAndDraw() {
    FontAtlas b;
    b.loadBuiltin();
    CHECK(b.glyph('A') && b.glyph('A')->hasBitmap);
    CHECK(b.measure("ABC", 44) > 0);
    CHECK(std::fabs(b.measure("AB", 22) * 2 - b.measure("AB", 44)) < 1e-3);
    DrawList dl;
    dl.clear(100, 50);
    dl.textIn(b, Rect{0, 0, 40, 20}, 16, rgb(0xFFFFFF), "A very long game title that must elide", Align::Left);
    float maxRight = 0;
    for (const DrawInstance& in : dl.instances()) maxRight = std::max(maxRight, in.rect[0] + in.rect[2]);
    CHECK(maxRight <= 40 + 8);
    size_t i = 0;
    CHECK_EQ(utf8Next("\xE2\x86\x92", i), 0x2192u);
    CHECK_EQ(i, size_t(3));
    FontAtlas ttf;
    std::string err;
    for (const char* cand : {"/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "/usr/share/fonts/TTF/DejaVuSans.ttf"}) {
        if (!isFile(cand)) continue;
        CHECK(ttf.loadTtf(cand, err));
        CHECK_EQ(ttf.width(), 2048);
        CHECK_EQ(ttf.height(), 2048);
        CHECK(ttf.glyph(0x2192) != nullptr);
        // Dynamic on-demand Cyrillic & Greek SDF rasterization bumps atlas revision cleanly
        uint64_t rev0 = ttf.revision();
        CHECK(ttf.glyph(0x0416) != nullptr && ttf.glyph(0x0416)->hasBitmap);  // 'Ж'
        CHECK(ttf.revision() > rev0);
        uint64_t rev1 = ttf.revision();
        CHECK(ttf.glyph(0x0416) != nullptr);  // Cached hit must NOT bump revision again!
        CHECK_EQ(ttf.revision(), rev1);
        CHECK(ttf.capHeight(44) > 20 && ttf.capHeight(44) < 44);
        break;
    }
    // Issue #1: Verify multi-font fallback renders Japanese Hiragana, Katakana, Kanji & Hangul without '?'
    if (isFile("/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc")) {
        FontAtlas cjk;
        loadBestFont(cjk, "", "/home/steamos/.local/share/Steam");
        uint64_t revBefore = cjk.revision();
        CHECK(cjk.glyph(0x3042) != nullptr && cjk.glyph(0x3042)->hasBitmap);  // Hiragana 'あ'
        CHECK(cjk.glyph(0x30C6) != nullptr && cjk.glyph(0x30C6)->hasBitmap);  // Katakana 'テ'
        CHECK(cjk.glyph(0x6771) != nullptr && cjk.glyph(0x6771)->hasBitmap);  // Kanji '東'
        CHECK(cjk.glyph(0x521D) != nullptr && cjk.glyph(0x521D)->hasBitmap);  // Kanji '初'
        CHECK(cjk.glyph(0xAC00) != nullptr && cjk.glyph(0xAC00)->hasBitmap);  // Hangul '가'
        CHECK(cjk.glyph(0x3000) != nullptr && cjk.glyph(0x3000)->advance > 10.0f);  // Fullwidth space
        CHECK(cjk.revision() > revBefore);
        DrawList jpDl;
        jpDl.clear(600, 80);
        jpDl.textIn(cjk, Rect{0, 0, 580, 40}, 22, rgb(0xFFFFFF),
                    "\xE6\x9D\xB1\xE6\x96\xB9Project \xC2\xB7 \xE5\x88\x9D\xE9\x9F\xB3\xE3\x83\x9F\xE3\x82\xAF",
                    Align::Left);
        CHECK(jpDl.instances().size() >= 12u);
    }
    CHECK(!ttf.loadTtf("/nonexistent.ttf", err));
}

static void testPngAndManifest() {
    std::vector<uint8_t> px(4 * 3 * 2, 0x7F);
    std::string png = encodePng(3, 2, px);
    CHECK_EQ(png.substr(0, 8), std::string("\x89PNG\r\n\x1a\n", 8));
    CHECK_EQ(png.substr(png.size() - 8), std::string("IEND\xAE\x42\x60\x82", 8));
    Json m;
    CHECK(Json::parse(buildVrManifest("/opt/x/sf_vr_hud", "/opt/x/icon.png"), m));
    const Json& app = m.get("applications").at(0);
    CHECK_EQ(app.get("app_key").asString(), std::string(kAppKey));
    CHECK(app.get("is_dashboard_overlay").asBool());
    CHECK_EQ(app.get("binary_path_linux").asString(), std::string("/opt/x/sf_vr_hud"));
    CHECK_EQ(app.get("binary_path_linux_arm").asString(), std::string("/opt/x/sf_vr_hud"));
}

static void testOpenVrMin() {
    void* table[80];
    for (int i = 0; i < 80; ++i) table[i] = reinterpret_cast<void*>(static_cast<uintptr_t>(0x1000 + i));
    auto f = ovr::fnSlot<ovr::fn::SetOverlayTexture>(table, ovr::kIVROverlayMethods, "SetOverlayTexture");
    CHECK_EQ(reinterpret_cast<uintptr_t>(f), uintptr_t(0x1000 + 58));
    CHECK(ovr::fnSlot<ovr::fn::SetOverlayTexture>(table, ovr::kIVROverlayMethods, "NoSuchMethod") == nullptr);
    std::map<std::string, std::string> env = readProcEnviron(getpid());
    CHECK(!env.empty());
    std::string root = makeTempDir();
    std::string json =
        "{\"consts\": [{\"constname\": \"IVROverlay_Version\", \"constval\": \"IVROverlay_028\"},"
        " {\"constname\": \"IVRSettings_Version\", \"constval\": \"IVRSettings_003\"}],"
        " \"methods\": [{\"classname\": \"vr::IVRSettings\", \"methodname\": \"GetSettingsErrorNameFromEnum\"},"
        " {\"classname\": \"vr::IVRSettings\", \"methodname\": \"SetInt32\"}]}";
    put(root + "/api.json", json);
    bool ok = true;
    std::string report = verifyAbiAgainstJson(root + "/api.json", ok);
    CHECK(!ok);  // truncated IVRSettings_003 method list must be flagged
    CHECK(report.find("IVROverlay_028") != std::string::npos);
    CHECK(report.find("IVRSettings_003 MISMATCH") != std::string::npos);
}

static void testIsolationLeaseAndVerifyStock() {
    std::string root = makeTempDir();
    HudPaths p = makeSteamTree(root);
    put(p.layerBuildDir + "/android/libXrApiLayer_SF_vr_upscale.so", "bionic");
    put(p.layerBuildDir + "/libXrApiLayer_SF_vr_upscale.so", "glibc");
    put(p.layerBuildDir + "/libsf_vr_openvr_upscale.so", "openvr_shim");
    put(p.layerBuildDir + "/libVkLayer_SF_vr_msrtss.so", "vk_msrtss");
    put(p.layerBuildDir + "/libVkLayer_SF_vr_compositor.so", "vk_comp");
    mkdirs(p.steamRoot + "/androidarm64");

    // Seed global live.ini and HL2VR live_658920.ini; editing Moss (885000) MUST NOT touch either!
    LiveConfig globalDef;
    globalDef.roi = 512;
    std::string err;
    CHECK(writeLiveConfigs(p, 0, globalDef, &err));
    LiveConfig hl2Cfg;
    hl2Cfg.mode = "sgsr2";
    hl2Cfg.renderPx = 1728;
    hl2Cfg.setExtra("compfuse", "1");
    CHECK(writeLiveConfigs(p, 658920, hl2Cfg, &err));

    FakeBridge vr;
    vr.active = 885000;
    vr.settings["steam.app.885000/resolutionOverride"] = 2160; // stock user override
    FakeLaunchOptions lo;
    lo.opts[885000] = "%command%";
    lo.opts[450390] = "%command%";

    HudApp app(p, &vr, &lo, false);
    app.onShown(1000.0);
    app.waitJobs();
    app.selectApp(885000);

    // Enable 885000 first, then change target resolution to 3024 & Hz to 120 and enable compfuse=1
    app.setEnabled(true);
    app.waitJobs();
    app.setTargetPx(3024);
    app.setHz(120);
    LiveConfig mossCfg = app.live();
    mossCfg.roi = 768;
    mossCfg.setExtra("compfuse", "1");
    app.setLive(mossCfg, true);
    app.onSceneChanged(1500.0);

    // Global live.ini and HL2VR live_658920.ini remain 100% untouched!
    CHECK_EQ(parseLiveIni(slurp(p.liveHost(0))).roi, 512);
    CHECK_EQ(parseLiveIni(slurp(p.liveHost(658920))).mode, std::string("sgsr2"));
    CHECK_EQ(parseLiveIni(slurp(p.liveHost(885000))).roi, 768);

    // Compositor lease is active for active scene 885000
    std::string leaseBytes = slurp(p.compositorLeaseHost());
    CHECK_EQ(leaseBytes.size(), sizeof(SfCompositorLeasePacket));
    if (leaseBytes.size() == sizeof(SfCompositorLeasePacket)) {
        SfCompositorLeasePacket pkt = {};
        std::memcpy(&pkt, leaseBytes.data(), sizeof(pkt));
        CHECK_EQ(pkt.activeAppId, 885000u);
        CHECK_EQ(pkt.compFuse, 1u);
    }

    // verifyAppStockState detects active LaunchOptions + active lease while enabled
    std::string stockRep;
    CHECK(!verifyAppStockState(p, 885000, stockRep));

    // Scene switch to disabled app 450390 immediately revokes compositor_lease.bin!
    vr.active = 450390;
    app.onSceneChanged(2000.0);
    leaseBytes = slurp(p.compositorLeaseHost());
    if (leaseBytes.size() == sizeof(SfCompositorLeasePacket)) {
        SfCompositorLeasePacket pkt = {};
        std::memcpy(&pkt, leaseBytes.data(), sizeof(pkt));
        CHECK_EQ(pkt.compFuse, 0u);
    }

    // Switch back to 885000 and disable -> restores stock LaunchOptions, stock resolutionOverride=2160
    // (from FakeBridge), and stock preferredRefreshRate=120 (from disk steamvr.vrsettings)!
    vr.active = 885000;
    app.onSceneChanged(2500.0);
    app.setEnabled(false);
    app.waitJobs();
    CHECK_EQ(lo.opts[885000], std::string("%command%"));
    CHECK_EQ(vr.settings["steam.app.885000/resolutionOverride"], 2160);
    CHECK_EQ(vr.settings["steam.app.885000/preferredRefreshRate"], 120);
    CHECK(verifyAppStockState(p, 885000, stockRep));

    // Orphaned FEX_MAXINST / PROTON_NO_NTSYNC in LaunchOptions must fail verifyAppStockState
    {
        ProfilesDb tmpDb(p.profilesJson());
        tmpDb.load();
        tmpDb.recordEnabled(885000, "%command%", "FEX_MAXINST=2000 %command%");
        tmpDb.save(nullptr);
        CHECK(!verifyAppStockState(p, 885000, stockRep));
        tmpDb.recordDisabled(885000);
        tmpDb.save(nullptr);
        CHECK(verifyAppStockState(p, 885000, stockRep));
    }

    // App 450390 has NO original steamvr.vrsettings keys:
    // Enabling without manually calling setTargetPx first automatically writes default resolutionOverride=3024
    // + preferredRefreshRate=90 + render_px=1920 (scale=0.6349), and disabling erases injected overrides via removeAppKey!
    app.selectApp(450390);
    app.setEnabled(true);
    app.waitJobs();
    CHECK_EQ(vr.settings["steam.app.450390/resolutionOverride"], 3024);
    CHECK_EQ(vr.settings["steam.app.450390/preferredRefreshRate"], 90);
    LiveConfig autoLive450 = parseLiveIni(slurp(p.liveHost(450390)));
    CHECK_EQ(autoLive450.renderPx, 1920);
    CHECK_NEAR(autoLive450.scale, 1920.0 / 3024.0, 1e-3);
    app.setEnabled(false);
    app.waitJobs();
    CHECK(vr.settings.find("steam.app.450390/resolutionOverride") == vr.settings.end());
    CHECK(vr.settings.find("steam.app.450390/preferredRefreshRate") == vr.settings.end());

    app.setEnabled(true);
    app.waitJobs();
    app.setTargetPx(2880);
    app.setHz(80);
    CHECK_EQ(vr.settings["steam.app.450390/resolutionOverride"], 2880);
    CHECK_EQ(vr.settings["steam.app.450390/preferredRefreshRate"], 80);
    app.setEnabled(false);
    app.waitJobs();
    CHECK(vr.settings.find("steam.app.450390/resolutionOverride") == vr.settings.end());
    CHECK(vr.settings.find("steam.app.450390/preferredRefreshRate") == vr.settings.end());

    // Offline uninstall simulation (restoreAllAppsToStock with SteamVR closed & Steam CEF closed!):
    // Enable both 885000 and 450390 (with Source Boost .cfg files + disk steamvr.vrsettings + disk localconfig.vdf),
    // then run restoreAllAppsToStock(p, nullptr, nullptr, rep) and verify 100% stock restoration on disk!
    {
        std::string labCfg = p.steamRoot + "/steamapps/common/The Lab/hlvr/cfg";
        mkdirs(labCfg);
        put(labCfg + "/mobile.cfg", "mat_forceaniso 2\n");
        put(labCfg + "/config.cfg", "bind \"SPACE\" \"+jump\"\nmat_forceaniso \"2\"\n");
        app.refreshGames();
        app.waitJobs();

        app.selectApp(885000);
        app.setEnabled(true);
        app.waitJobs();
        app.setTargetPx(3024);
        app.setHz(120);

        app.selectApp(450390);
        app.setEnabled(true);
        app.waitJobs();
        app.setTargetPx(2880);
        app.setHz(80);
        app.setGameBoostPreset(GameBoostPreset::Balanced);
        app.waitJobs();
        CHECK(fileExists(labCfg + "/sf_vr_boost.cfg"));

        // Write simulated on-disk steamvr.vrsettings and userdata/777/config/localconfig.vdf reflecting active SRL state
        put(p.steamRoot + "/config/steamvr.vrsettings",
            "{\n"
            "   \"steam.app.885000\" : {\n"
            "      \"resolutionOverride\" : 3024,\n"
            "      \"preferredRefreshRate\" : 120,\n"
            "      \"sharpeningOverride\" : 2\n"
            "   },\n"
            "   \"steam.app.450390\" : {\n"
            "      \"resolutionOverride\" : 2880,\n"
            "      \"preferredRefreshRate\" : 80,\n"
            "      \"sharpeningOverride\" : 2\n"
            "   }\n"
            "}\n");
        std::string lcfgPath = p.steamRoot + "/userdata/777/config/localconfig.vdf";
        put(lcfgPath,
            "\"UserLocalConfigStore\"\n{\n\t\"Software\"\n\t{\n\t\t\"Valve\"\n\t\t{\n\t\t\t\"Steam\"\n\t\t\t{\n"
            "\t\t\t\t\"apps\"\n\t\t\t\t{\n"
            "\t\t\t\t\t\"885000\"\n\t\t\t\t\t{\n\t\t\t\t\t\t\"LaunchOptions\"\t\t\"" + lo.opts[885000] + "\"\n\t\t\t\t\t}\n"
            "\t\t\t\t\t\"450390\"\n\t\t\t\t\t{\n\t\t\t\t\t\t\"LaunchOptions\"\t\t\"LD_PRELOAD=libsf_vr_openvr_upscale.so SF_VR_ENABLE_OPENVR=1 %command% -nouserclip +exec sf_vr_boost.cfg\"\n\t\t\t\t\t}\n"
            "\t\t\t\t}\n\t\t\t}\n\t\t}\n\t}\n}\n");

        std::string restoreRep;
        CHECK(restoreAllAppsToStock(p, /*vr=*/nullptr, /*lo=*/nullptr, restoreRep));
        CHECK(restoreRep.find("Restored 2 game(s)") != std::string::npos);

        // Verify both apps pass 100% stock audit on disk!
        CHECK(verifyAppStockState(p, 885000, stockRep));
        CHECK(verifyAppStockState(p, 450390, stockRep));

        // Verify steamvr.vrsettings restored 885000's stock 2160/120 (removing sharpeningOverride) and erased 450390 completely!
        Json diskVr;
        CHECK(Json::parse(slurp(p.steamRoot + "/config/steamvr.vrsettings"), diskVr));
        CHECK_EQ(static_cast<int>(diskVr.get("steam.app.885000").get("resolutionOverride").asNumber(0)), 2160);
        CHECK_EQ(static_cast<int>(diskVr.get("steam.app.885000").get("preferredRefreshRate").asNumber(0)), 120);
        CHECK(!diskVr.get("steam.app.885000").has("sharpeningOverride"));
        CHECK(!diskVr.has("steam.app.450390"));
    }
}

static void testFlatTheaterSessionAndUi() {
    std::string root = makeTempDir();
    HudPaths p = makeSteamTree(root);
    // Stage fake flat VRS .so so ensureLayersStaged stages VkLayer_SF_vr_flat_vrs.json
    put(p.layerBuildDir + "/" + kVkFlatVrsSoName, "ELF_FLAT_VRS");
    // Add flat-only title LEGO Builder's Journey (1544360): .exe present, zero OpenXR/OpenVR/APK
    put(p.steamRoot + "/steamapps/appmanifest_1544360.acf", acf(1544360, "LEGO Builder's Journey", "LEGO Builders Journey"));
    put(p.steamRoot + "/steamapps/common/LEGO Builders Journey/LEGO Builders Journey.exe", "pe");
    put(p.steamRoot + "/steamapps/common/LEGO Builders Journey/UnityPlayer.dll", "pe");

    // Also add UE4 flat title Redout (517710) shipping unused ThirdParty OpenVR+OpenXR DLLs while Steam has 0 VR launch opts
    put(p.steamRoot + "/steamapps/appmanifest_517710.acf", acf(517710, "Redout: Enhanced Edition", "Redout"));
    put(p.steamRoot + "/steamapps/common/Redout/redout/Binaries/Win64/redout-Win64-Shipping.exe", "pe");
    put(p.steamRoot + "/steamapps/common/Redout/Engine/Binaries/ThirdParty/OpenVR/openvr_api.dll", "dll");
    put(p.steamRoot + "/steamapps/common/Redout/Engine/Binaries/ThirdParty/OpenXR/openxr_loader.dll", "dll");

    // Also add Hybrid VR+Flat title Ragnarock (1345820): OpenVR DLL + Steam reports both VR (eType=5) & Flat (0x100)
    put(p.steamRoot + "/steamapps/appmanifest_1345820.acf", acf(1345820, "Ragnarock", "Ragnarock"));
    put(p.steamRoot + "/steamapps/common/Ragnarock/Ragnarock.exe", "pe");
    put(p.steamRoot + "/steamapps/common/Ragnarock/Engine/Binaries/ThirdParty/OpenVR/openvr_api.dll", "dll");
    put(p.layerBuildDir + "/" + kOpenVrShimSoName, "ELF_OVR");
    put(p.layerBuildDir + "/" + kVkCompositorSoName, "ELF_COMP");

    FakeBridge vr;
    FakeLaunchOptions lo;
    lo.opts[1544360] = "-windowed %command% -dx11";
    lo.vrTypes[517710] = 0;                        // Flat-only Steam launch options
    lo.vrTypes[1345820] = 5 | kLaunchFlagHasFlat;  // Hybrid OpenVR + Flat launch options

    FontAtlas font;
    font.loadBuiltin();
    Ui ui(font);
    HudApp app(p, &vr, &lo, false);
    UiDriver d{ui, app};
    app.refreshGames();
    app.waitJobs();
    d.frame();

    const GameInfo* lego = nullptr;
    const GameInfo* redout = nullptr;
    const GameInfo* ragna = nullptr;
    for (const GameInfo& g : app.games()) {
        if (g.appid == 1544360u) lego = &g;
        if (g.appid == 517710u) redout = &g;
        if (g.appid == 1345820u) ragna = &g;
    }
    CHECK(lego != nullptr);
    CHECK(redout != nullptr);
    CHECK(ragna != nullptr);
    if (!lego || !redout || !ragna) return;
    CHECK(lego->runtime == GameRuntime::FlatTheater);
    CHECK(!lego->supportsHybridFlat);
    CHECK(redout->runtime == GameRuntime::FlatTheater);
    CHECK(ragna->runtime == GameRuntime::OpenVrLegacy);
    CHECK(ragna->supportsHybridFlat);
    CHECK(!redout->cpuAffinity);

    // Verify Hybrid VR <-> Flat mode switcher on 1345820 while enabled!
    app.selectApp(1345820);
    d.frame();
    CHECK(findWidget(ui, "game.hybridmode.0").w > 0);
    CHECK(findWidget(ui, "game.hybridmode.1").w > 0);
    CHECK(d.click("game.enable"));  // Enable in VR mode first
    app.waitJobs();
    d.frame();
    CHECK(lo.opts[1345820].find("SF_VR_ENABLE_OPENVR=1") != std::string::npos);
    CHECK(lo.opts[1345820].find("SF_VR_ENABLE_FLAT_VRS=1") == std::string::npos);
    CHECK(d.click("game.launch"));
    app.waitJobs();
    CHECK_EQ(lo.launchedVrCefAppId, 1345820u);  // Explicitly picks bIsVRLaunchOption via Steam CEF!

    // Switch live from VR -> Flat: tears down SteamVR overrides, writes SF_VR_ENABLE_FLAT_VRS=1, unlocks 1080p!
    CHECK(d.click("game.hybridmode.1"));
    app.waitJobs();
    d.frame();
    CHECK(lo.opts[1345820].find("SF_VR_ENABLE_FLAT_VRS=1") != std::string::npos);
    CHECK(lo.opts[1345820].find("SF_VR_ENABLE_OPENVR=1") == std::string::npos);
    CHECK_EQ(lo.resOverrides[1345820], std::string("1920x1080"));
    CHECK(findWidget(ui, "flat.res.0").w > 0);
    CHECK(d.click("game.launch"));
    app.waitJobs();
    CHECK_EQ(lo.launchedFlatAppId, 1345820u);
    lo.launchedFlatAppId = 0u;

    // Switch back Flat -> VR: restores Default flat res, writes SF_VR_ENABLE_OPENVR=1!
    CHECK(d.click("game.hybridmode.0"));
    app.waitJobs();
    d.frame();
    CHECK(lo.opts[1345820].find("SF_VR_ENABLE_OPENVR=1") != std::string::npos);
    CHECK(lo.opts[1345820].find("SF_VR_ENABLE_FLAT_VRS=1") == std::string::npos);
    CHECK_EQ(lo.resOverrides[1345820], std::string("Default"));
    CHECK(d.click("game.enable"));  // Disable -> 100% stock!
    app.waitJobs();
    std::string ragStockRep;
    CHECK(verifyAppStockState(p, 1345820, ragStockRep));
    // Launching 1345820 promoted it to the top of the library by LastPlayed recency!
    CHECK_EQ(app.games()[0].appid, 1345820u);
    lego = nullptr;
    for (const GameInfo& g : app.games()) {
        if (g.appid == 1544360u) lego = &g;
    }
    CHECK(lego != nullptr);
    if (!lego) return;
    CHECK(!lego->cpuAffinity);  // default OFF per Astra 8.4
    CHECK(!lego->enabled);

    app.selectApp(1544360);
    d.frame();
    // Dedicated Flat Theater UI rendered (no VR next.target / live.mode widgets!)
    CHECK(findWidget(ui, "flat.res.0").w > 0);
    CHECK(findWidget(ui, "flat.res.1").w > 0);
    CHECK(findWidget(ui, "flat.res.2").w > 0);
    CHECK(findWidget(ui, "flat.quality.0").w > 0);
    CHECK(findWidget(ui, "flat.quality.1").w > 0);
    CHECK(findWidget(ui, "flat.fps_limit").w > 0);
    CHECK(findWidget(ui, "flat.fovea").w > 0);
    CHECK(findWidget(ui, "flat.eyetrack").w > 0);
    CHECK(findWidget(ui, "flat.debug").w > 0);
    CHECK(findWidget(ui, "next.target.0").w <= 0);
    CHECK(findWidget(ui, "live.mode.0").w <= 0);
    for (const auto& kv : ui.layout) {
        CHECK(kv.second.x >= 0 && kv.second.y >= 0);
        CHECK(kv.second.right() <= 1280.5f && kv.second.bottom() <= 800.5f);
    }

    // Locked while OFF: clicking flat.eyetrack shows toast at TOP of window without enabling, and flat.sharp.info tooltip exists
    CHECK(findWidget(ui, "flat.sharp.info").w > 0);
    CHECK(std::fabs(findWidget(ui, "flat.eyetrack").cy() - findWidget(ui, "flat.debug").cy()) < 4.0f);
    // Verify two separate Theater cards: Window res lives in the lower WINDOW & PERFORMANCE card well below Eye track!
    CHECK(findWidget(ui, "flat.res.0").y > findWidget(ui, "flat.eyetrack").bottom() + 40.0f);
    CHECK(d.click("flat.eyetrack"));
    CHECK(app.status().text.find("Enable upscale") != std::string::npos);

    // Enable Theater VRS -> stages VkLayer_SF_vr_flat_vrs.json, sets SF_VR_ENABLE_FLAT_VRS=1, never touches SteamVR video!
    int prevVrSets = vr.setCalls;
    CHECK(d.click("game.enable"));
    app.waitJobs();
    d.frame();
    CHECK_EQ(vr.setCalls, prevVrSets);  // ZERO SteamVR resolutionOverride/preferredRefreshRate/sharpeningOverride writes!
    CHECK(fileExists(p.hostVulkanFlatManifest()));
    CHECK(fileExists(p.vkFlatVrsSoHost()));
    CHECK(lo.opts[1544360].find("SF_VR_ENABLE_FLAT_VRS=1") != std::string::npos);
    CHECK(lo.opts[1544360].find("SF_VR_FLAT_APPID=1544360") != std::string::npos);
    CHECK(lo.opts[1544360].find("SF_VR_ENGINE_PROFILE=unity") != std::string::npos);
    CHECK(lo.opts[1544360].find("DISABLE_VULKAN_FDM_INJECTION_LAYER=1") != std::string::npos);
    CHECK(lo.opts[1544360].find("STEAM_LAUNCH_WRAPPER_FDM=0") != std::string::npos);
    CHECK_EQ(lo.resOverrides[1544360], std::string("1920x1080"));
    CHECK(d.click("flat.res.2"));  // Switch Window res -> 2560x1440 (1440p SSAA)
    app.waitJobs();
    CHECK_EQ(lo.resOverrides[1544360], std::string("2560x1440"));

    // Verify Theater FPS Limiter slider (30..120 step 10 + Off at right end):
    // 1. Center of [30..130] == 80 FPS -> writes fps_limit=80 into flat/1544360/live.ini
    CHECK(d.click("flat.fps_limit"));
    CHECK_EQ(readFlatLiveConfig(p, 1544360).fpsLimit, 80u);
    // 2. Right end of slider (130) == Off (Unlimited) -> writes fps_limit=0 into flat/1544360/live.ini
    {
        d.frame();
        Rect sr = findWidget(ui, "flat.fps_limit");
        d.in.x = sr.right() - 2.0f;
        d.in.y = sr.cy();
        d.in.inside = true;
        d.frame();
        d.in.down = d.in.pressed = true;
        d.frame();
        d.in.down = false;
        d.in.released = true;
        d.frame();
        CHECK_EQ(readFlatLiveConfig(p, 1544360).fpsLimit, 0u);
    }
    // 3. Left end of slider (30) == 30 FPS -> writes fps_limit=30
    {
        d.frame();
        Rect sr = findWidget(ui, "flat.fps_limit");
        d.in.x = sr.x + 2.0f;
        d.in.y = sr.cy();
        d.in.inside = true;
        d.frame();
        d.in.down = d.in.pressed = true;
        d.frame();
        d.in.down = false;
        d.in.released = true;
        d.frame();
        CHECK_EQ(readFlatLiveConfig(p, 1544360).fpsLimit, 30u);
    }

    // Launch flat game -> calls launchFlatGame (NOT VR launchApp!)
    CHECK(d.click("game.launch"));
    app.waitJobs();
    CHECK_EQ(lo.launchedFlatAppId, 1544360u);
    CHECK_EQ(vr.launchedAppId, 0u);

    // Simulate active flat game session handshake (`synthetic_test: true`) + live theater overlay gaze!
    std::string flatDir = p.flatAppDirHost(1544360);
    mkdirs(flatDir);
    put(flatDir + "/session_9999_abcdef01.json",
        "{\n"
        "  \"schema\": 1,\n"
        "  \"appid\": 1544360,\n"
        "  \"pid\": 9999,\n"
        "  \"nonce\": \"abcdef01\",\n"
        "  \"swapchain_gen\": 2,\n"
        "  \"width\": 1920,\n"
        "  \"height\": 1080,\n"
        "  \"synthetic_test\": true\n"
        "}\n");
    vr.theaterVisible = true;
    vr.theaterUV[0] = 0.70f;
    vr.theaterUV[1] = 0.30f;

    app.pollBackgroundAffinity(d.now + 300.0);
    CHECK(app.needsFastBackgroundPoll());

    std::string gazeRaw = slurp(flatDir + "/gaze_abcdef01.bin");
    CHECK_EQ(gazeRaw.size(), sizeof(SfTheaterGazePacket));
    if (gazeRaw.size() == sizeof(SfTheaterGazePacket)) {
        SfTheaterGazePacket pkt{};
        std::memcpy(&pkt, gazeRaw.data(), sizeof(pkt));
        CHECK_EQ(pkt.magic, kSfTheaterGazeMagic);
        CHECK_EQ(pkt.sessionNonce, uint64_t(0xabcdef01ULL));
        CHECK_EQ(pkt.appid, 1544360u);
        CHECK((pkt.flags & kSfTheaterRequiredActiveFlags) == kSfTheaterRequiredActiveFlags);
        CHECK_NEAR(pkt.gazeUV[0], 0.70f, 1e-4);
        CHECK_NEAR(pkt.gazeUV[1], 0.30f, 1e-4);
    }
    // Verify on-head diagnostic snapshot is written and preserved intact across off-head standby!
    CHECK(fileExists(flatDir + "/gaze_diag_abcdef01.json"));
    vr.theaterVisible = false;
    app.pollBackgroundAffinity(d.now + 320.0);
    std::string diagAfterStandby = slurp(flatDir + "/gaze_diag_abcdef01.json");
    CHECK(diagAfterStandby.find("0.70000") != std::string::npos);
    vr.theaterVisible = true;

    // Toggle Foveal HUD (`flat.debug`) + Theater Upscaler (`flat.upscale` -> Crisp, `flat.sharp` -> High)
    // and verify widget bounds, flat/1544360/live.ini, and theater_compositor_lease.bin lifecycle!
    d.frame();
    for (const auto& kv : ui.layout) {
        CHECK(kv.second.x >= 0 && kv.second.y >= 0);
        CHECK(kv.second.right() <= 1280.5f && kv.second.bottom() <= 800.5f);
    }
    CHECK(findWidget(ui, "flat.upscale.2").w > 0);
    CHECK(d.click("flat.upscale.2"));  // Crisp
    CHECK(d.click("flat.sharp.2"));    // High
    CHECK(d.click("flat.debug"));
    CHECK(slurp(p.flatLiveHost(1544360)).find("debug=1") != std::string::npos);
    CHECK_EQ(readFlatLiveConfig(p, 1544360).upscale, uint8_t(SF_THEATER_UPSCALE_CRISP));
    CHECK_EQ(readFlatLiveConfig(p, 1544360).sharpTier, uint8_t(2));

    // Advance >200 ms so FlatSessionManager reloads live.ini and publishes theater_compositor_lease.bin!
    app.pollBackgroundAffinity(d.now + 560.0);
    std::string thLeaseRaw = slurp(p.theaterCompositorLeaseHost());
    CHECK_EQ(thLeaseRaw.size(), sizeof(SfTheaterCompositorLeasePacket));
    if (thLeaseRaw.size() == sizeof(SfTheaterCompositorLeasePacket)) {
        SfTheaterCompositorLeasePacket tp{};
        std::memcpy(&tp, thLeaseRaw.data(), sizeof(tp));
        CHECK_EQ(tp.activeAppId, 1544360u);
        CHECK_EQ(tp.upscaleMode, uint8_t(SF_THEATER_UPSCALE_CRISP));
        CHECK_EQ(tp.sharpTier, uint8_t(2));
        CHECK_EQ(tp.overlayVisible, uint8_t(1));
    }

    // Opening SteamVR Dashboard (`vr.theaterVisible = false`) MUST immediately revoke theater_compositor_lease.bin!
    vr.theaterVisible = false;
    app.pollBackgroundAffinity(d.now + 570.0);
    thLeaseRaw = slurp(p.theaterCompositorLeaseHost());
    if (thLeaseRaw.size() == sizeof(SfTheaterCompositorLeasePacket)) {
        SfTheaterCompositorLeasePacket tp{};
        std::memcpy(&tp, thLeaseRaw.data(), sizeof(tp));
        CHECK_EQ(tp.overlayVisible, uint8_t(0));
        CHECK_EQ(tp.upscaleMode, uint8_t(SF_THEATER_UPSCALE_STOCK));
    }
    vr.theaterVisible = true;
    app.pollBackgroundAffinity(d.now + 580.0);

    // Verify 720p (`height: 720`) + `upscale=2` strictly honors user `fovea_deg = 10.0` (never silently clamped to 15 deg)!
    {
        SfFlatConfig c10 = readFlatLiveConfig(p, 1544360);
        c10.foveaDeg = 10.0f;
        c10.upscale = SF_THEATER_UPSCALE_CRISP;
        CHECK(writeFlatLiveConfig(p, 1544360, c10));
        put(flatDir + "/session_9999_abcdef01.json",
            "{\n"
            "  \"schema\": 1,\n"
            "  \"appid\": 1544360,\n"
            "  \"pid\": 9999,\n"
            "  \"nonce\": \"abcdef01\",\n"
            "  \"swapchain_gen\": 3,\n"
            "  \"width\": 1280,\n"
            "  \"height\": 720,\n"
            "  \"synthetic_test\": true\n"
            "}\n");
        app.pollBackgroundAffinity(d.now + 860.0);
        std::string g720 = slurp(flatDir + "/gaze_abcdef01.bin");
        if (g720.size() == sizeof(SfTheaterGazePacket)) {
            SfTheaterGazePacket gp{};
            std::memcpy(&gp, g720.data(), sizeof(gp));
            // FakeBridge default protectionMarginDeg is 1.0 deg -> 10.0 + 1.0 = 11.0 deg (cos(11 deg) = 0.98163)
            CHECK_NEAR(gp.cosFovea, sfCosDegClamped(11.0f), 1e-4);
        }
    }
    put(flatDir + "/status_abcdef01.json",
        "{\n"
        "  \"schema\": 1,\n"
        "  \"backend\": \"flat_vrs\",\n"
        "  \"appid\": 1544360,\n"
        "  \"pid\": 9999,\n"
        "  \"mode\": \"theater_vrs\",\n"
        "  \"enabled\": true,\n"
        "  \"debug\": true,\n"
        "  \"swapchain\": [1920, 1080],\n"
        "  \"present_fps\": 90.0,\n"
        "  \"gpu_ms\": 4.35,\n"
        "  \"gaze_age_ms\": 8.2,\n"
        "  \"rendering_instances\": 21,\n"
        "  \"selected_instances\": 3,\n"
        "  \"secondary_instances\": 18,\n"
        "  \"map_uploads\": 60,\n"
        "  \"debug_ring_draws\": 60,\n"
        "  \"coverage_1x1\": 0.12,\n"
        "  \"coverage_2x2\": 0.88,\n"
        "  \"coverage_4x4\": 0.0,\n"
        "  \"reason\": \"active\"\n"
        "}\n");
    CHECK(app.tickPerfOverlay(d.now + 950.0, true));
    DrawList perfDl;
    perfDl.clear(816, 154);
    app.drawPerfOverlay(perfDl, font, 816, 154);
    CHECK(!perfDl.instances().empty());

    // verifyAppStockState MUST fail while active flat lease & LaunchOptions exist!
    std::string stockRep;
    CHECK(!verifyAppStockState(p, 1544360, stockRep));

    // Starting a VR Scene game (`vr.active = 885000`) immediately revokes the flat gaze packet!
    vr.active = 885000;
    app.pollBackgroundAffinity(d.now + 600.0);
    gazeRaw = slurp(flatDir + "/gaze_abcdef01.bin");
    if (gazeRaw.size() == sizeof(SfTheaterGazePacket)) {
        SfTheaterGazePacket pkt{};
        std::memcpy(&pkt, gazeRaw.data(), sizeof(pkt));
        CHECK_EQ(pkt.flags, 0u);
    }
    vr.active = 0;

    // Re-activate flat session, then toggle Theater VRS OFF -> revokes gaze packet & restores exact stock LaunchOptions!
    app.pollBackgroundAffinity(d.now + 900.0);
    app.setEnabled(false);
    app.waitJobs();
    CHECK_EQ(lo.opts[1544360], std::string("-windowed %command% -dx11"));
    CHECK(!fileExists(flatDir + "/gaze_diag_abcdef01.json"));
    bool cleanAfterDisable = verifyAppStockState(p, 1544360, stockRep);
    if (!cleanAfterDisable) std::fprintf(stderr, "stockRep for 1544360: %s\n", stockRep.c_str());
    CHECK(cleanAfterDisable);

    // Legacy pre-release Flat VRS profile migration -> idempotent refresh -> disable -> 100% stock restoration!
    {
        ProfilesDb migDb(p.profilesJson());
        migDb.load();
        std::string legacyLo =
            "SF_VR_ENABLE_FLAT_VRS=1 SF_VR_FLAT_APPID=1544360 SF_VR_FLAT_DIR=" + p.flatAppDirHost(1544360) +
            " DXVK_CONFIG=\"dxgi.maxFrameLatency=1;d3d11.maxFrameLatency=1;d3d9.maxFrameLatency=1\" -windowed %command% -dx11";
        migDb.recordEnabled(1544360, "-windowed %command% -dx11", legacyLo);
        migDb.save(nullptr);
        lo.opts[1544360] = legacyLo;
        SfFlatConfig legCfg{};
        legCfg.enabled = true;
        legCfg.mode = SF_FLAT_MODE_THEATER_VRS;
        CHECK(writeFlatLiveConfig(p, 1544360, legCfg));

        app.refreshGames();
        app.waitJobs();
        d.frame();
        std::string afterFirstMig = lo.opts[1544360];
        CHECK(afterFirstMig.find("SF_VR_ENGINE_PROFILE=unity") != std::string::npos);
        CHECK(afterFirstMig.find("DISABLE_VULKAN_FDM_INJECTION_LAYER=1") != std::string::npos);
        CHECK(afterFirstMig.find("STEAM_LAUNCH_WRAPPER_FDM=0") != std::string::npos);

        // Second refresh must be 100% idempotent (no duplicate tokens)
        app.refreshGames();
        app.waitJobs();
        d.frame();
        CHECK_EQ(lo.opts[1544360], afterFirstMig);

        app.selectApp(1544360);
        d.frame();
        app.setEnabled(false);
        app.waitJobs();
        CHECK_EQ(lo.opts[1544360], std::string("-windowed %command% -dx11"));
        std::string migStockRep;
        CHECK(verifyAppStockState(p, 1544360, migStockRep));
    }

    // Curated Flat / Theater preset verification on Tetris Effect: Connected (1003590, hybrid UE4 title):
    put(p.steamRoot + "/steamapps/appmanifest_1003590.acf",
        acf(1003590, "Tetris Effect: Connected", "Tetris Effect Connected"));
    put(p.steamRoot + "/steamapps/common/Tetris Effect Connected/TetrisEffect-Win64-Shipping.exe", "pe");
    put(p.steamRoot + "/steamapps/common/Tetris Effect Connected/Engine/Binaries/ThirdParty/OpenVR/openvr_api.dll", "dll");
    lo.vrTypes[1003590] = 5 | kLaunchFlagHasFlat;
    lo.resOverrides[1003590] = "Default";
    app.refreshGames();
    app.waitJobs();
    d.frame();

    app.selectApp(1003590);
    d.frame();
    CHECK(d.click("game.hybridmode.1"));  // Switch Tetris Effect to Flat Theater mode
    app.waitJobs();
    d.frame();
    CHECK(findWidget(ui, "flat.preset.0").w > 0);
    CHECK(findWidget(ui, "flat.preset.1").w <= 0);
    CHECK_EQ(app.matchingFlatPreset(), -1);
    for (const auto& kv : ui.layout) {
        CHECK(kv.second.x >= 0 && kv.second.y >= 0);
        CHECK(kv.second.right() <= 1280.5f && kv.second.bottom() <= 800.5f);
    }

    // Locked while OFF: clicking flat.preset.0 mutates nothing and shows toast
    CHECK(d.click("flat.preset.0"));
    CHECK(!fileExists(p.flatLiveHost(1003590)));
    CHECK(app.status().text.find("Enable upscale") != std::string::npos);

    // Enable Theater VRS (defaults to 1920x1080 + Stock upscaler -> preset not yet matched)
    CHECK(d.click("game.enable"));
    app.waitJobs();
    d.frame();
    CHECK_EQ(lo.resOverrides[1003590], std::string("1920x1080"));
    CHECK_EQ(app.matchingFlatPreset(), -1);

    // Click Curated Preset "Balanced" (`flat.preset.0`) -> 720p ("Default") + SGSR 1 Med + 2x2 VRS @ 90 FPS, 13 deg!
    CHECK(d.click("flat.preset.0"));
    app.waitJobs();
    d.frame();
    CHECK_EQ(lo.resOverrides[1003590], std::string("Default"));
    CHECK_EQ(app.matchingFlatPreset(), 0);
    SfFlatConfig tetBal = readFlatLiveConfig(p, 1003590);
    CHECK(tetBal.enabled);
    CHECK_EQ(static_cast<int>(tetBal.mode), static_cast<int>(SF_FLAT_MODE_THEATER_VRS));
    CHECK(tetBal.eyetrack);
    CHECK_NEAR(tetBal.foveaDeg, 13.0f, 1e-4);
    CHECK_NEAR(tetBal.midDeg, 24.0f, 1e-4);
    CHECK_EQ(tetBal.maxFragment, uint8_t(2));
    CHECK_EQ(tetBal.fpsLimit, 90u);
    CHECK_EQ(tetBal.upscale, uint8_t(SF_THEATER_UPSCALE_CALM));
    CHECK_EQ(tetBal.sharpTier, uint8_t(1));
    CHECK(tetBal.upscaleFxaa);

    // Scroll down to Foveal HUD toggle (`flat.debug`) and verify toggling debug ring keeps "Balanced" matched!
    d.in.inside = true;
    d.in.x = 900.0f;
    d.in.y = 500.0f;
    d.in.scroll = 200.0f;
    d.frame();
    d.in.scroll = 0.0f;
    for (int step = 0; step < 12; ++step) {
        d.now += 25.0;
        d.frame();
    }
    CHECK(findWidget(ui, "flat.debug").w > 0);
    CHECK(d.click("flat.debug"));
    CHECK(readFlatLiveConfig(p, 1003590).debug);
    CHECK_EQ(app.matchingFlatPreset(), 0);

    // Disable Theater VRS -> 100% stock restoration verified!
    app.setEnabled(false);
    app.waitJobs();
    bool tetClean = verifyAppStockState(p, 1003590, stockRep);
    if (!tetClean) std::fprintf(stderr, "stockRep for 1003590: %s\n", stockRep.c_str());
    CHECK(tetClean);

    // Also verify Tetris Effect: Connected (1003590) in 3D VR mode (`game.hybridmode.0`):
    // Clicking Curated Preset "Balanced" (`preset.0`) applies 1440 -> 2880 @ 80 Hz, SGSR 1, scenevrs=2, and SF_VR_ENABLE_SCENE_VRS=1!
    CHECK(d.click("game.hybridmode.0"));
    app.waitJobs();
    d.frame();
    CHECK(findWidget(ui, "preset.0").w > 0);
    CHECK_EQ(app.matchingPreset(), -1);
    CHECK(d.click("game.enable"));
    app.waitJobs();
    d.frame();
    CHECK(d.click("preset.0"));
    app.waitJobs();
    d.frame();
    CHECK_EQ(app.matchingPreset(), 0);
    CHECK_EQ(vr.settings["steam.app.1003590/resolutionOverride"], 2880);
    CHECK_EQ(vr.settings["steam.app.1003590/preferredRefreshRate"], 80);
    CHECK_EQ(vr.settings["steam.app.1003590/sharpeningOverride"], kValveSharpeningForceOff);
    LiveConfig tetVrLive = parseLiveIni(slurp(p.liveHost(1003590)));
    CHECK_EQ(tetVrLive.mode, std::string("sgsr1"));
    CHECK_EQ(tetVrLive.renderPx, 1440);
    CHECK_EQ(tetVrLive.roi, 384);
    CHECK_NEAR(tetVrLive.sharpness, 0.45, 1e-4);
    CHECK_EQ(tetVrLive.getExtraInt("scenevrs", 0), 2);
    CHECK_EQ(tetVrLive.getExtraInt("zerocopy", 0), 1);
    CHECK_EQ(tetVrLive.getExtraInt("affinity", 0), 1);
    CHECK(lo.opts[1003590].find("SF_VR_ENABLE_OPENVR=1") != std::string::npos);
    CHECK(lo.opts[1003590].find("SF_VR_ENABLE_SCENE_VRS=1") != std::string::npos);

    app.setEnabled(false);
    app.waitJobs();
    CHECK(verifyAppStockState(p, 1003590, stockRep));
}

static void testLibraryRecencyAndFavorites() {
    std::string root = makeTempDir();
    HudPaths p;
    p.steamRoot = root + "/Steam";
    p.layerBuildDir = root + "/build";
    p.hostOpenxrDir = root + "/openxr/implicit.d";
    p.hostVulkanDir = root + "/vulkan/implicit.d";
    std::string sa = p.steamRoot + "/steamapps";

    auto acfLp = [](uint32_t id, const std::string& name, const std::string& dir, uint64_t lp) {
        return strfmt("\"AppState\"\n{\n\t\"appid\"\t\t\"%u\"\n\t\"name\"\t\t\"%s\"\n"
                      "\t\"installdir\"\t\t\"%s\"\n\t\"LastPlayed\"\t\t\"%llu\"\n}\n",
                      id, name.c_str(), dir.c_str(), static_cast<unsigned long long>(lp));
    };

    // 4 games:
    //  - 1001 "Zeta Drift": LastPlayed = 2000 (launched more recently than Alpha, older than Beta)
    //  - 1002 "Beta Rush":  LastPlayed = 5000 (most recently launched overall)
    //  - 1003 "Delta Zero": LastPlayed = 0    (never launched -> alphabetical fallback)
    //  - 1004 "Alpha Core": LastPlayed = 0 in .acf, 1500 in localconfig.vdf, 0 favorite
    //  - 1005 "Charlie VR": LastPlayed = 0    (never launched -> alphabetical before Delta Zero)
    put(sa + "/appmanifest_1001.acf", acfLp(1001, "Zeta Drift", "Zeta", 2000));
    put(sa + "/common/Zeta/zeta.apk", "apk");
    put(sa + "/appmanifest_1002.acf", acfLp(1002, "Beta Rush", "Beta", 5000));
    put(sa + "/common/Beta/beta.apk", "apk");
    put(sa + "/appmanifest_1003.acf", acfLp(1003, "Delta Zero", "Delta", 0));
    put(sa + "/common/Delta/delta.apk", "apk");
    put(sa + "/appmanifest_1004.acf", acfLp(1004, "Alpha Core", "Alpha", 0));
    put(sa + "/common/Alpha/alpha.apk", "apk");
    put(sa + "/appmanifest_1005.acf", acfLp(1005, "Charlie VR", "Charlie", 0));
    put(sa + "/common/Charlie/charlie.apk", "apk");

    put(p.steamRoot + "/userdata/42/config/localconfig.vdf",
        "\"UserLocalConfigStore\"\n{\n\t\"Software\"\n\t{\n\t\t\"Valve\"\n\t\t{\n\t\t\t\"Steam\"\n\t\t\t{\n"
        "\t\t\t\t\"apps\"\n\t\t\t\t{\n\t\t\t\t\t\"1004\"\n\t\t\t\t\t{\n\t\t\t\t\t\t\"LastPlayed\"\t\t\"1500\"\n"
        "\t\t\t\t\t}\n\t\t\t\t}\n\t\t\t}\n\t\t}\n\t}\n}\n");

    FakeBridge vr;
    FakeLaunchOptions lo;
    FontAtlas font;
    font.loadBuiltin();
    Ui ui(font);
    HudApp app(p, &vr, &lo, false);
    UiDriver d{ui, app};
    app.refreshGames();
    app.waitJobs();
    d.frame();

    // Expected initial order (no favorites):
    //   1. Beta Rush  (5000)
    //   2. Zeta Drift (2000)
    //   3. Alpha Core (1500 from localconfig.vdf)
    //   4. Charlie VR (0 -> 'c' < 'd')
    //   5. Delta Zero (0)
    CHECK_EQ(app.games().size(), size_t(5));
    if (app.games().size() == 5) {
        CHECK_EQ(app.games()[0].appid, 1002u);
        CHECK_EQ(app.games()[1].appid, 1001u);
        CHECK_EQ(app.games()[2].appid, 1004u);
        CHECK_EQ(app.games()[3].appid, 1005u);
        CHECK_EQ(app.games()[4].appid, 1003u);
    }

    // Pin Delta Zero (0) and Alpha Core (1500) + Zeta Drift (2000) to Favorites via row star & header star!
    CHECK(d.click("game.fav.1003"));  // Delta Zero (lp=0) -> Favorite
    CHECK(d.click("game.fav.1004"));  // Alpha Core (lp=1500) -> Favorite
    app.selectApp(1001);              // Zeta Drift (lp=2000)
    d.frame();
    CHECK(d.click("game.fav"));       // Header star -> Favorite!

    // Favorites sublist must be at top sorted by LastPlayed desc (Zeta 2000, Alpha 1500, Delta 0),
    // followed by non-favorites sorted by LastPlayed desc then A-Z (Beta 5000, Charlie 0)!
    if (app.games().size() == 5) {
        CHECK_EQ(app.games()[0].appid, 1001u);
        CHECK(app.games()[0].favorite);
        CHECK_EQ(app.games()[1].appid, 1004u);
        CHECK(app.games()[1].favorite);
        CHECK_EQ(app.games()[2].appid, 1003u);
        CHECK(app.games()[2].favorite);
        CHECK_EQ(app.games()[3].appid, 1002u);
        CHECK(!app.games()[3].favorite);
        CHECK_EQ(app.games()[4].appid, 1005u);
        CHECK(!app.games()[4].favorite);
    }

    // Verify persistence across HudApp reload + unpinning Zeta Drift drops it back behind Beta Rush (5000 > 2000)!
    {
        HudApp app2(p, &vr, &lo, false);
        app2.refreshGames();
        app2.waitJobs();
        if (app2.games().size() == 5) {
            CHECK_EQ(app2.games()[0].appid, 1001u);
            CHECK_EQ(app2.games()[1].appid, 1004u);
            CHECK_EQ(app2.games()[2].appid, 1003u);
        }
        app2.setFavorite(1001, false);
        if (app2.games().size() == 5) {
            CHECK_EQ(app2.games()[0].appid, 1004u);  // Fav (1500)
            CHECK_EQ(app2.games()[1].appid, 1003u);  // Fav (0)
            CHECK_EQ(app2.games()[2].appid, 1002u);  // Non-fav Beta (5000)
            CHECK_EQ(app2.games()[3].appid, 1001u);  // Non-fav Zeta (2000)
            CHECK_EQ(app2.games()[4].appid, 1005u);  // Non-fav Charlie (0)
        }
    }
}

static void testTheaterGeometryAndReset() {
    // 1. Exact 2x2 Gram-matrix solver (`sfSolveScreenPlaneUV`) on a yawed + slightly non-orthogonal (~84 deg) basis
    const float eye[3] = {0.15f, 1.55f, 0.05f};
    const float scrO[3] = {-1.80f, 2.40f, -3.20f};
    const float axU[3] = {3.40f, 0.12f, -0.85f};
    const float axV[3] = {0.18f, -1.95f, -0.10f};  // non-zero dot(axU, axV) != 0!
    const float targetU = 0.73f, targetV = 0.28f;
    float pt[3] = {
        scrO[0] + targetU * axU[0] + targetV * axV[0],
        scrO[1] + targetU * axU[1] + targetV * axV[1],
        scrO[2] + targetU * axU[2] + targetV * axV[2],
    };
    float dir[3] = {pt[0] - eye[0], pt[1] - eye[1], pt[2] - eye[2]};
    CHECK(sfNormalize3(dir));
    float solvedU = 0.0f, solvedV = 0.0f;
    CHECK(sfSolveScreenPlaneUV(eye, dir, scrO, axU, axV, solvedU, solvedV));
    CHECK_NEAR(solvedU, targetU, 1e-5);
    CHECK_NEAR(solvedV, targetV, 1e-5);

    // 2. Canonical sub-rectangle basis mapping (`sfMapSubrectScreenBasis`)
    float gu = 0.50f, gv = 0.35f;
    float oSub[3] = {-2.0f, 2.5f, -4.0f};
    float uSub[3] = {4.0f, 0.0f, 0.0f};
    float vSub[3] = {0.0f, -2.0f, 0.0f};
    // Panel point at (0.50, 0.35) before subrect canonicalization
    const float origPtX = oSub[0] + gu * uSub[0];
    const float origPtY = oSub[1] + gv * vSub[1];
    CHECK(sfMapSubrectScreenBasis(0.20f, 0.10f, 0.80f, 0.90f, gu, gv, oSub, uSub, vSub));
    CHECK_NEAR(gu, 0.50f, 1e-5);
    CHECK_NEAR(gv, 0.3125f, 1e-5);
    // Canonicalized P_game(gu, gv) must equal exact same 3D world point!
    CHECK_NEAR(oSub[0] + gu * uSub[0], origPtX, 1e-5);
    CHECK_NEAR(oSub[1] + gv * vSub[1], origPtY, 1e-5);
    // Out-of-subrect gaze hit must reject cleanly (-> neutral 1x1 fallback, never clamped offset!)
    float badU = 0.05f, badV = 0.50f;
    CHECK(!sfMapSubrectScreenBasis(0.20f, 0.10f, 0.80f, 0.90f, badU, badV, oSub, uSub, vSub));

    // 3. Tightened Jacobian orthogonality (`0.03f` rejects 68-deg skewed axes while accepting true 90-deg panels)
    float jO[3]{}, jU[3]{}, jV[3]{};
    const float h0[3] = {0.0f, 1.5f, -3.0f};
    const float hSkew1[3] = {1.0f, 1.5f, -3.0f};
    const float hSkew2[3] = {0.45f, 0.5f, -3.0f};  // ~66 deg skew -> must reject!
    CHECK(!sfBuildJacobianScreenBasis(h0, 0.5f, 0.5f, hSkew1, 0.8f, 0.5f, hSkew2, 0.5f, 0.8f, jO, jU, jV));
    const float hOrth2[3] = {0.0f, 0.5f, -3.0f};
    CHECK(sfBuildJacobianScreenBasis(h0, 0.5f, 0.5f, hSkew1, 0.8f, 0.5f, hOrth2, 0.5f, 0.8f, jO, jU, jV));

    // 4. Opening HUD (`onShown`) and `onTheaterReset` invalidate calibration & bump mappingGeneration!
    std::string root = makeTempDir();
    HudPaths p = makeSteamTree(root);
    FakeBridge vr;
    FakeLaunchOptions lo;
    HudApp app(p, &vr, &lo, false);
    int inv0 = vr.theaterInvalidations;
    app.onShown(1000.0);
    CHECK(vr.theaterInvalidations > inv0);
    int inv1 = vr.theaterInvalidations;
    app.onTheaterReset();
    CHECK_EQ(vr.theaterInvalidations, inv1 + 1);

    // 5. Trusted Gaze Broker 48-byte ABI + OpenVrLegacy broker eligibility + dynamic protectionMarginDeg
    CHECK(usesOpenXrGazeBroker(GameRuntime::OpenVrLegacy));
    TrustedGazeObservation obs{};
    obs.valid = true;
    obs.independentRaw = true;
    obs.calibEpoch = 7u;
    obs.confidencePct = 94u;
    obs.protectionMarginDeg = 3.25f;
    obs.leftNdc[0] = 0.12f;  obs.leftNdc[1] = -0.08f;
    obs.rightNdc[0] = 0.10f; obs.rightNdc[1] = -0.08f;
    CHECK(writeTrustedGazeBrokerPacket(p, 40ULL, obs));
    std::string rawBroker = slurp(p.gazeBrokerHost());
    CHECK_EQ(rawBroker.size(), size_t(48));
    if (rawBroker.size() == sizeof(SfGazeBrokerPacket)) {
        SfGazeBrokerPacket bp{};
        std::memcpy(&bp, rawBroker.data(), sizeof(bp));
        CHECK_EQ(bp.magic, kSfGazeBrokerMagic);
        CHECK_EQ(bp.version, kSfGazeBrokerVersion);
        CHECK_EQ(bp.hwValid, uint8_t(1));
        CHECK((bp.brokerFlags & SF_GAZE_BROKER_FLAG_TRUSTED_AUTHORITY) != 0u);
        CHECK((bp.brokerFlags & SF_GAZE_BROKER_FLAG_INDEPENDENT_RAW) != 0u);
        CHECK((bp.brokerFlags & SF_GAZE_BROKER_FLAG_FORCE_NEUTRAL) == 0u);
        CHECK_EQ(bp.calibEpochLo, uint8_t(7));
        CHECK_EQ(bp.confidencePct, uint8_t(94));
        CHECK_NEAR(bp.protectionMarginDeg, 3.25, 1e-4);
    }

    // Verify invalid / off-head observation publishes FORCE_NEUTRAL while keeping TRUSTED_AUTHORITY set!
    obs.valid = false;
    obs.forceNeutral = true;
    obs.protectionMarginDeg = 12.0f;
    CHECK(writeTrustedGazeBrokerPacket(p, 42ULL, obs));
    rawBroker = slurp(p.gazeBrokerHost());
    if (rawBroker.size() == sizeof(SfGazeBrokerPacket)) {
        SfGazeBrokerPacket bp{};
        std::memcpy(&bp, rawBroker.data(), sizeof(bp));
        CHECK_EQ(bp.hwValid, uint8_t(0));
        CHECK((bp.brokerFlags & SF_GAZE_BROKER_FLAG_TRUSTED_AUTHORITY) != 0u);
        CHECK((bp.brokerFlags & SF_GAZE_BROKER_FLAG_FORCE_NEUTRAL) != 0u);
    }
}

static void testSettingsAutoStartUnloadAndUpdater() {
    // 1. Semver & GitHub Release JSON / SHA256SUMS parsing checks
    CHECK(parseSemverTag("v0.0.3").valid);
    CHECK(parseSemverTag("v0.0.3 (bf162df8a123)").valid);
    CHECK(!parseSemverTag("local \xC2\xB7 Dec 27, 2026 21:05").valid);
    CHECK(isNewerReleaseTag("v0.0.3", "v0.0.4"));
    CHECK(isNewerReleaseTag("v0.0.9 (11223344)", "v0.1.0"));
    CHECK(isNewerReleaseTag("v0.1.0-rc.1", "v0.1.0"));
    CHECK(!isNewerReleaseTag("v0.1.0", "v0.1.0-rc.1"));
    CHECK(!isNewerReleaseTag("v0.1.0", "v0.1.0"));
    CHECK(!isNewerReleaseTag("local \xC2\xB7 Dec 27, 2026 21:05", "v9.9.9"));

    const std::string ghJson =
        "{\n"
        "  \"tag_name\": \"v0.0.4\",\n"
        "  \"name\": \"SteamFrame Super Resolution Layer v0.0.4\",\n"
        "  \"draft\": false,\n"
        "  \"prerelease\": false,\n"
        "  \"published_at\": \"2026-12-28T04:00:00Z\",\n"
        "  \"html_url\": \"https://github.com/khmyznikov/steamframe-super-resolution/releases/tag/v0.0.4\",\n"
        "  \"assets\": [\n"
        "    {\"name\": \"SHA256SUMS\", \"size\": 283, "
        "\"browser_download_url\": \"https://github.com/khmyznikov/steamframe-super-resolution/releases/download/v0.0.4/SHA256SUMS\"},\n"
        "    {\"name\": \"steamframe-super-resolution-v0.0.4-linux-arm64.tar.gz\", \"size\": 812345, "
        "\"browser_download_url\": \"https://github.com/khmyznikov/steamframe-super-resolution/releases/download/v0.0.4/steamframe-super-resolution-v0.0.4-linux-arm64.tar.gz\"}\n"
        "  ]\n"
        "}\n";
    GithubReleaseInfo parsedRel = parseGithubReleaseJson(ghJson);
    CHECK(parsedRel.ok);
    CHECK_EQ(parsedRel.tagName, std::string("v0.0.4"));
    CHECK_EQ(parsedRel.tarballName, std::string("steamframe-super-resolution-v0.0.4-linux-arm64.tar.gz"));
    CHECK(!parsedRel.sha256Url.empty());

    const std::string sumsTxt =
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef  install.sh\n"
        "FEDCBA9876543210FEDCBA9876543210FEDCBA9876543210FEDCBA9876543210 *steamframe-super-resolution-v0.0.4-linux-arm64.tar.gz\n";
    CHECK_EQ(findExpectedSha256(sumsTxt, "steamframe-super-resolution-v0.0.4-linux-arm64.tar.gz"),
             std::string("fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210"));

    // Untrusted non-GitHub asset URLs must be rejected!
    GithubReleaseInfo badUrlRel = parseGithubReleaseJson(
        "{\"tag_name\": \"v0.0.5\", \"assets\": [{\"name\": \"steamframe-super-resolution-v0.0.5-linux-arm64.tar.gz\", "
        "\"browser_download_url\": \"https://evil.example.com/steamframe-super-resolution-v0.0.5-linux-arm64.tar.gz\"}]}");
    CHECK(!badUrlRel.ok);

    // 2. Fake ServiceControlClient + Fake ReleaseUpdateClient end-to-end UI & lifecycle checks
    struct FakeServiceControl : ServiceControlClient {
        bool enabled = true;
        int setCalls = 0;
        int stopCalls = 0;
        int restartCalls = 0;
        bool lastRestartKeepAutoStart = true;
        bool queryServiceEnabled(bool) const override { return enabled; }
        bool setServiceAutoStart(bool en, std::string&) override {
            enabled = en;
            ++setCalls;
            return true;
        }
        bool requestStopService(std::string&) override {
            ++stopCalls;
            return true;
        }
        bool requestRestartAfterUpdate(bool keepAutoStart, std::string&) override {
            lastRestartKeepAutoStart = keepAutoStart;
            ++restartCalls;
            return true;
        }
    } fakeSvc;

    struct FakeUpdater : ReleaseUpdateClient {
        GithubReleaseInfo nextRel{};
        int fetchCalls = 0;
        int installCalls = 0;
        bool failInstall = false;
        GithubReleaseInfo fetchLatestRelease(const std::string&) override {
            ++fetchCalls;
            return nextRel;
        }
        bool downloadAndInstallRelease(const GithubReleaseInfo&, const std::string& prefix,
                                       const std::string&, std::string& err) override {
            ++installCalls;
            if (failInstall) {
                err = "SHA-256 mismatch on downloaded release bundle";
                return false;
            }
            mkdirs(prefix + "/bin");
            put(prefix + "/bin/sf_vr_hud", "ELF_NEW_V004");
            return true;
        }
    } fakeUpd;
    fakeUpd.nextRel = parsedRel;

    std::string root = makeTempDir();
    HudPaths p = makeSteamTree(root);
    p.installPrefix = root + "/sf-vr-hud";
    put(p.layerBuildDir + "/android/libXrApiLayer_SF_vr_upscale.so", "bionic");
    mkdirs(p.steamRoot + "/androidarm64");

    FakeBridge vr;
    FakeLaunchOptions lo;
    lo.opts[885000] = "%command%";

    FontAtlas font;
    font.loadBuiltin();
    Ui ui(font);

    // Constructing HudApp with a GitHub release version ("v0.0.3") automatically checks GitHub on startup!
    HudApp app(p, &vr, &lo, /*asyncJobs=*/false, &fakeSvc, &fakeUpd, "v0.0.3");
    app.waitJobs();
    UiDriver d{ui, app};
    app.refreshGames();
    app.waitJobs();
    d.frame();

    CHECK(app.isGithubReleaseInstall());
    CHECK_EQ(fakeUpd.fetchCalls, 1);
    CHECK(app.updateState() == UpdateState::Available);
    CHECK_EQ(app.latestRelease().tagName, std::string("v0.0.4"));

    // Enable game 885000 first so we can verify Unload App NEVER reverts game settings!
    app.selectApp(885000);
    app.setEnabled(true);
    app.waitJobs();
    std::string enabledOptsBeforeUnload = lo.opts[885000];
    CHECK(enabledOptsBeforeUnload.find("LEPTON_ENV_SF_VR_ENABLE_OPENXR=1") != std::string::npos);

    // Open App Settings via header button & verify every widget stays inside [0..1280, 0..800]
    CHECK(d.click("header.settings"));
    CHECK(app.settingsOpen());
    d.frame();
    for (const auto& kv : ui.layout) {
        CHECK(kv.second.x >= 0 && kv.second.y >= 0);
        CHECK(kv.second.right() <= 1280.5f && kv.second.bottom() <= 800.5f);
    }
    CHECK(findWidget(ui, "settings.autostart").w > 0);
    CHECK(findWidget(ui, "settings.unload").w > 0);
    CHECK(findWidget(ui, "settings.autoupdate").w > 0);
    CHECK(findWidget(ui, "settings.check_update").w > 0);
    CHECK(findWidget(ui, "settings.install_update").w > 0);

    // Toggle Start on Boot OFF -> updates ProfilesDb, systemd unit, and OpenVR SetApplicationAutoLaunch!
    CHECK(app.autoStartEnabled());
    CHECK(d.click("settings.autostart"));
    app.waitJobs();
    CHECK(!app.autoStartEnabled());
    CHECK(!fakeSvc.enabled);
    CHECK(!vr.autoLaunchVal);
    {
        ProfilesDb reloaded(p.profilesJson());
        reloaded.load();
        CHECK(reloaded.hasAutoStart());
        CHECK(!reloaded.autoStart(true));
    }

    // Toggle Auto-Update ON -> persisted in ProfilesDb
    CHECK(!app.autoUpdateEnabled());
    CHECK(d.click("settings.autoupdate"));
    CHECK(app.autoUpdateEnabled());

    // Click Unload App -> stops daemon WITHOUT reverting enabled game LaunchOptions / live_885000.ini!
    CHECK(!app.shouldUnload());
    CHECK(d.click("settings.unload"));
    CHECK(app.shouldUnload());
    CHECK_EQ(fakeSvc.stopCalls, 1);
    CHECK(vr.overlayHidden);
    CHECK_EQ(lo.opts[885000], enabledOptsBeforeUnload);
    CHECK(fileExists(p.liveHost(885000)));

    // 3. Startup Auto-Update behavior when `auto_update = true` in ProfilesDb:
    //    (a) If a VR game is actively running (`vr.active = 885000`), startup check finds v0.0.4
    //        but defers installation so gameplay is NEVER interrupted!
    vr.active = 885000;
    {
        HudApp busyGameApp(p, &vr, &lo, /*asyncJobs=*/false, &fakeSvc, &fakeUpd, "v0.0.3");
        busyGameApp.pollBackgroundAffinity(2000.0);
        CHECK_EQ(fakeUpd.fetchCalls, 2);
        CHECK_EQ(fakeUpd.installCalls, 0);
        CHECK(busyGameApp.updateState() == UpdateState::Available);
        CHECK(!busyGameApp.shouldRestartIntoUpdate());
    }

    //    (b) When idle (`vr.active = 0`), startup check with `auto_update = true` automatically
    //        downloads, installs, preserves `auto_start = false`, and triggers clean restart!
    vr.active = 0;
    {
        HudApp autoUpdApp(p, &vr, &lo, /*asyncJobs=*/false, &fakeSvc, &fakeUpd, "v0.0.3");
        autoUpdApp.pollBackgroundAffinity(3000.0);
        CHECK_EQ(fakeUpd.fetchCalls, 3);
        CHECK_EQ(fakeUpd.installCalls, 1);
        CHECK_EQ(fakeSvc.restartCalls, 1);
        CHECK(!fakeSvc.lastRestartKeepAutoStart);  // preserved user's auto_start=false!
        CHECK(autoUpdApp.shouldRestartIntoUpdate());
        CHECK_EQ(autoUpdApp.updatedBinaryPath(), p.installPrefixHost() + "/bin/sf_vr_hud");
    }
}

static void testEyeTrackingLogUsercalUnpoison() {
    // Replay exact verbatim Steam Frame `Steam/logs/eyetracking.txt` lines:
    // 1. Old daemon PID=2504 poisoned state MUST be cleared when active PID=2474 starts up!
    const std::string logStream =
        "Sun Dec 27 2026 19:22:07.882610 [Info] - startup with PID=2504, cmd=/opt/steamvr/tools/eyetracking/bin/linuxarm64/eyetracking\n"
        "Sun Dec 27 2026 20:09:45.676177 [Info] - Usercal solve (14.2 ms): L rot (1.23 -9.49 -1.52) deg k 1.073, R rot (0.25 -9.03 0.25) deg k 1.008\n"
        "Sun Dec 27 2026 20:09:45.676210 [Info] - Usercal terms: click n 7 rms 7.82, stereo n 63 rms 1.40, overlay n 20 (2 trimmed) rms 2.10, vor n 8 rms 1.15\n"
        "Mon Dec 28 2026 15:02:13.249894 [Info] - startup with PID=2474, cmd=/opt/steamvr/tools/eyetracking/bin/linuxarm64/eyetracking\n";

    EyeTrackingLogState st{};
    st.ingestText(logStream);
    CHECK_EQ(st.logPid, 2474);
    CHECK_EQ(st.live.solveCount, 0u);
    CHECK(std::fabs(st.live.eye[0].rotDeg[1]) < 1e-6f); // Startup with PID=2474 wiped stale PID=2504 Usercal!

    // 2. Clean on-gaze click solves (click rms <= 3.5 deg, stereo rms <= 2.8 deg) populate BOTH `live` AND clean personal visual-axis median!
    const std::string cleanSolves =
        "Mon Dec 28 2026 15:06:22.400422 [Info] - Usercal solve (11.1 ms): L rot (-2.80 -1.36 -1.55) deg k 1.045, R rot (-2.55 -2.26 0.27) deg k 1.007\n"
        "Mon Dec 28 2026 15:06:22.400455 [Info] - Usercal terms: click n 1 rms 0.70, stereo n 64 rms 1.15, overlay n 24 (2 trimmed) rms 1.90, vor n 10 rms 0.95\n"
        "Mon Dec 28 2026 15:08:52.712505 [Info] - Usercal solve (10.8 ms): L rot (-2.75 -1.49 -1.45) deg k 1.049, R rot (-3.07 -2.01 0.14) deg k 1.003\n"
        "Mon Dec 28 2026 15:08:52.712540 [Info] - Usercal terms: click n 2 rms 0.59, stereo n 64 rms 1.08, overlay n 28 (3 trimmed) rms 1.75, vor n 12 rms 0.92\n"
        "Mon Dec 28 2026 15:09:49.556666 [Info] - Usercal solve (12.0 ms): L rot (-2.88 -1.58 -1.54) deg k 1.046, R rot (-2.94 -1.94 -0.10) deg k 0.999\n"
        "Mon Dec 28 2026 15:09:49.556700 [Info] - Usercal terms: click n 4 rms 2.02, stereo n 64 rms 1.22, overlay n 30 (3 trimmed) rms 1.82, vor n 14 rms 1.01\n";
    st.ingestText(cleanSolves);
    CHECK_EQ(st.live.solveCount, 3u);
    CHECK_EQ(st.cleanCount, 3u);
    CHECK(st.hasCleanMedian);
    const float cleanAlphaBeforePoison = st.medianAlphaRad;
    const float cleanBetaBeforePoison  = st.medianBetaRad;
    CHECK(std::fabs(cleanAlphaBeforePoison - (+1.76f * kSfDeg2Rad)) < (0.15f * kSfDeg2Rad));
    CHECK(std::fabs(cleanBetaBeforePoison  - (-2.91f * kSfDeg2Rad)) < (0.15f * kSfDeg2Rad));

    // 3. Dashboard toggling (`15 Hz <-> 100 Hz`) + runaway off-gaze HUD click poisoning (`rms = 13.99..15.31 deg`):
    //    - `pendingPhysicalRewear` MUST remain false across Dashboard frequency transitions!
    //    - `live` MUST track exact poisoned `L/R rot & k` so `sfUndoValveUsercal` cancels 100% of the 18.6 deg shift!
    //    - `medianAlphaRad` / `medianBetaRad` MUST completely reject poisoned solves (`click_rms > 3.5 deg`)!
    //    - `solveHoldFrames` MUST arm to 2 on the >1 deg step jump!
    const std::string poisonedRunaway =
        "Mon Dec 28 2026 15:11:32.393982 [Info] - setting eye tracking frequency to 100 Hz (requested: 120)\n"
        "Mon Dec 28 2026 15:11:53.030975 [Info] - Usercal solve (16.4 ms): L rot (-11.79 -13.10 -4.83) deg k 1.028, R rot (-10.03 -18.51 1.15) deg k 1.003\n"
        "Mon Dec 28 2026 15:11:53.031010 [Info] - Usercal terms: click n 7 rms 15.31, stereo n 64 rms 2.40, overlay n 32 (8 trimmed) rms 4.50, vor n 14 rms 1.30\n"
        "Mon Dec 28 2026 15:12:03.658482 [Info] - setting eye tracking frequency to 15 Hz (requested: 10)\n"
        "Mon Dec 28 2026 15:14:21.747047 [Info] - Usercal solve (15.8 ms): L rot (-12.96 -14.20 -5.26) deg k 1.055, R rot (-11.64 -20.31 0.46) deg k 0.972\n"
        "Mon Dec 28 2026 15:14:21.747082 [Info] - Usercal terms: click n 7 rms 13.99, stereo n 64 rms 2.15, overlay n 32 (7 trimmed) rms 4.10, vor n 16 rms 1.25\n";
    st.ingestText(poisonedRunaway);
    CHECK(!st.pendingPhysicalRewear);
    CHECK_EQ(st.live.solveCount, 5u);
    CHECK_EQ(st.cleanCount, 3u); // Zero poisoned solves admitted!
    CHECK_EQ(st.solveHoldFrames, 2u);
    CHECK(std::fabs(st.live.clickRmsDeg - 13.99f) < 1e-4f);
    CHECK(std::fabs(st.live.eye[0].rotDeg[0] - (-12.96f)) < 1e-4f);
    CHECK(std::fabs(st.live.eye[0].rotDeg[1] - (-14.20f)) < 1e-4f);
    CHECK(std::fabs(st.live.eye[0].k - 1.055f) < 1e-4f);
    CHECK(std::fabs(st.live.eye[1].rotDeg[1] - (-20.31f)) < 1e-4f);
    CHECK(std::fabs(st.live.eye[1].k - 0.972f) < 1e-4f);
    // Clean personal prior stayed 100% immune to poisoned clicks!
    CHECK(std::fabs(st.medianAlphaRad - cleanAlphaBeforePoison) < 1e-6f);
    CHECK(std::fabs(st.medianBetaRad  - cleanBetaBeforePoison)  < 1e-6f);

    // 4. Physical HMD removal & re-wear (`HMD off, stopping eye tracking` -> `HMD on, starting eye tracking`)
    //    MUST set `pendingPhysicalRewear = true` and clear old-wear sample ring (`cleanCount == 0`) while keeping
    //    provisional `cleanBaseline` until the new wear solves cleanly!
    const std::string hmdRewear =
        "Mon Dec 28 2026 15:18:00.000000 [Info] - HMD off, stopping eye tracking\n"
        "Mon Dec 28 2026 15:18:09.000000 [Info] - HMD on, starting eye tracking\n";
    st.ingestText(hmdRewear);
    CHECK(st.pendingPhysicalRewear);
    CHECK(!st.hmdOffSeen);
    CHECK_EQ(st.cleanCount, 0u);
    CHECK(st.hasCleanBaseline);

    // 4b. Realistic higher HMD sit (`L = -7.39 deg, k = 1.108`, `R = -4.04 deg, k = 1.062`), off-gaze click spike
    //     quarantine (`L = -20.65 deg`), single-solve rejection, and 3-solve corroborated passive recovery
    //     (`L = -10.47 deg, k = 1.132`, `R = -7.53 deg, k = 1.157`, `click n 7 rms 8.75`, `vor n 48 rms 1.04`)!
    {
        st.ingestText(
            "Thu Dec 31 2026 00:01:50.666227 [Info] - Usercal solve (5.0 ms): L rot (-7.39 1.70 -0.78) deg k 1.108, R rot (-4.04 -0.40 3.01) deg k 1.062\n"
            "Thu Dec 31 2026 00:01:50.666375 [Info] - Usercal terms: click n 7 rms 2.89, stereo n 300 rms 1.98, overlay n 64 (0 trimmed) rms 1.68, vor n 48 rms 1.24 (deg)\n");
        CHECK_EQ(st.cleanCount, 1u); // Pure new-wear fit, zero dilution from prior wear!
        CHECK_NEAR(st.cleanBaseline.eye[0].rotDeg[0], -7.39f, 1e-4);
        CHECK_NEAR(st.cleanBaseline.eye[1].rotDeg[0], -4.04f, 1e-4);
        CHECK_NEAR(st.cleanBaseline.eye[0].k, 1.108f, 1e-4);
        CHECK_NEAR(st.cleanBaseline.eye[1].k, 1.062f, 1e-4);

        // Off-gaze click (`corrected 18.8`) + spike to `-17.52 / -20.65 deg` MUST be quarantined!
        st.ingestText(
            "Thu Dec 31 2026 00:02:03.392623 [Info] - Usercal click accepted: L used (raw 26.4, corrected 18.8, sigma 1.5), R used (raw 23.8, corrected 20.0, sigma 2.0) (deg)\n"
            "Thu Dec 31 2026 00:02:03.401473 [Info] - Usercal solve (7.7 ms): L rot (-11.01 3.92 -3.56) deg k 1.170, R rot (-7.63 2.26 0.83) deg k 1.157\n"
            "Thu Dec 31 2026 00:02:03.401714 [Info] - Usercal terms: click n 7 rms 6.74, stereo n 300 rms 2.09, overlay n 64 (0 trimmed) rms 1.75, vor n 48 rms 1.27 (deg)\n"
            "Thu Dec 31 2026 00:03:05.324914 [Info] - Usercal solve (2.8 ms): L rot (-20.65 4.98 -1.55) deg k 1.215, R rot (-17.43 3.95 1.24) deg k 1.159\n"
            "Thu Dec 31 2026 00:03:05.325204 [Info] - Usercal terms: click n 7 rms 12.64, stereo n 300 rms 2.23, overlay n 64 (0 trimmed) rms 1.73, vor n 48 rms 1.31 (deg)\n");
        CHECK_EQ(st.cleanCount, 1u);
        CHECK_NEAR(st.cleanBaseline.eye[1].rotDeg[0], -4.04f, 1e-4);

        // First jump back (`step > 1.5 deg`) and first 2 settled solves MUST NOT promote prematurely (`streak < 3`)!
        st.ingestText(
            "Thu Dec 31 2026 00:03:06.199511 [Info] - Usercal solve (10.4 ms): L rot (-11.02 1.06 1.08) deg k 1.149, R rot (-7.32 -0.66 3.92) deg k 1.085\n"
            "Thu Dec 31 2026 00:03:06.199860 [Info] - Usercal terms: click n 7 rms 8.94, stereo n 300 rms 2.18, overlay n 64 (0 trimmed) rms 1.56, vor n 48 rms 1.29 (deg)\n"
            "Thu Dec 31 2026 00:04:06.987138 [Info] - Usercal solve (3.0 ms): L rot (-10.33 1.04 -1.69) deg k 1.142, R rot (-7.50 -0.49 4.73) deg k 1.081\n"
            "Thu Dec 31 2026 00:04:06.987449 [Info] - Usercal terms: click n 7 rms 9.02, stereo n 300 rms 2.15, overlay n 64 (0 trimmed) rms 1.58, vor n 48 rms 1.26 (deg)\n"
            "Thu Dec 31 2026 00:05:08.250179 [Info] - Usercal solve (2.8 ms): L rot (-10.31 1.02 -1.00) deg k 1.171, R rot (-7.32 -0.55 2.78) deg k 1.080\n"
            "Thu Dec 31 2026 00:05:08.250571 [Info] - Usercal terms: click n 7 rms 8.97, stereo n 300 rms 2.15, overlay n 64 (0 trimmed) rms 1.47, vor n 48 rms 1.26 (deg)\n");
        CHECK_EQ(st.cleanCount, 1u); // Only 2 consistent settled solves so far -> not promoted yet!
        CHECK_EQ(st.recoveryStreak, 2u);

        // 3rd & 4th consistent passive-corroborated solves atomically rebase `cleanRing` onto the new fit (`4` clean solves)!
        st.ingestText(
            "Thu Dec 31 2026 00:25:47.661852 [Info] - Usercal solve (5.1 ms): L rot (-10.28 0.66 2.97) deg k 1.125, R rot (-7.79 -0.43 7.38) deg k 1.086\n"
            "Thu Dec 31 2026 00:25:47.662136 [Info] - Usercal terms: click n 7 rms 9.02, stereo n 300 rms 2.12, overlay n 64 (0 trimmed) rms 1.60, vor n 48 rms 1.12 (deg)\n"
            "Thu Dec 31 2026 00:26:48.455186 [Info] - Usercal solve (2.8 ms): L rot (-10.47 0.98 2.40) deg k 1.132, R rot (-7.53 -0.70 1.44) deg k 1.157\n"
            "Thu Dec 31 2026 00:26:48.455393 [Info] - Usercal terms: click n 7 rms 8.75, stereo n 300 rms 2.22, overlay n 64 (0 trimmed) rms 1.64, vor n 48 rms 1.04 (deg)\n");
        CHECK_EQ(st.cleanCount, 4u);
        CHECK_NEAR(st.cleanBaseline.eye[0].rotDeg[0], -10.32f, 0.20f);
        CHECK_NEAR(st.cleanBaseline.eye[1].rotDeg[0], -7.515f, 0.20f);
        CHECK_NEAR(st.cleanBaseline.eye[1].k, 1.0835f, 0.08f);
    }

    // 5. End-to-end 3D VR `OpenVrRuntime::sampleTrustedEyeGaze` + 2D Theater monocular `sampleTheaterOverlay`
    //    verification against synthetic `eye-server.mmap`:
    const char* mockSo = std::getenv("SF_TEST_MOCK_OPENVR_SO");
    if (mockSo && mockSo[0] != '\0') {
        std::string td = makeTempDir();
        std::string logFile = td + "/eyetracking.txt";
        std::string mmapFile = td + "/eye-server.mmap";
        const int selfPid = static_cast<int>(getpid());
        put(logFile, strfmt(
            "Tue Dec 29 2026 15:50:00.000000 [Info] - startup with PID=%d, cmd=/opt/steamvr/tools/eyetracking/bin/linuxarm64/eyetracking\n"
            "Tue Dec 29 2026 15:56:52.609270 [Info] - Usercal solve (2.4 ms): L rot (-6.02 16.38 2.83) deg k 1.048, R rot (-2.30 12.16 2.63) deg k 1.077\n"
            "Tue Dec 29 2026 15:56:52.609566 [Info] - Usercal terms: click n 7 rms 14.37, stereo n 300 rms 2.96, overlay n 64 (0 trimmed) rms 1.86, vor n 48 rms 1.27 (deg)\n",
            selfPid));

        // Construct/update a 0x300-byte `eye-server.mmap` snapshot IN-PLACE (preserving inode for `MAP_SHARED`)!
        auto writeMmapSnap = [&](uint32_t seqVal, const float calL[3], const float calR[3],
                                 const float rawL[3], const float rawR[3],
                                 float wL, float wR, float varDiag) {
            struct timespec tsNow{};
            clock_gettime(CLOCK_MONOTONIC_RAW, &tsNow);
            const double nowRawSec = static_cast<double>(tsNow.tv_sec) + static_cast<double>(tsNow.tv_nsec) * 1e-9;
            std::vector<uint8_t> mm(0x300, 0);
            const uint32_t verVal = 1u;
            const float dv[3] = {varDiag, varDiag, varDiag};
            std::memcpy(mm.data() + kSfEyeServerOffS2CSeq, &seqVal, 4);
            uint8_t* pay = mm.data() + kSfEyeServerOffS2CPayload;
            std::memcpy(pay + 0,   &verVal,    4);
            std::memcpy(pay + 5,   &nowRawSec, 8);
            std::memcpy(pay + 13,  calL,       12);
            std::memcpy(pay + 25,  calR,       12);
            std::memcpy(pay + 73,  rawL,       12);
            std::memcpy(pay + 85,  rawR,       12);
            std::memcpy(pay + 97,  dv,         12);
            std::memcpy(pay + 109, dv,         12);
            std::memcpy(pay + 121, &wL,        4);
            std::memcpy(pay + 125, &wR,        4);
            FILE* fp = std::fopen(mmapFile.c_str(), "r+b");
            if (!fp) fp = std::fopen(mmapFile.c_str(), "wb");
            CHECK(fp != nullptr);
            if (fp) {
                CHECK(std::fwrite(mm.data(), 1, mm.size(), fp) == mm.size());
                std::fflush(fp);
                std::fclose(fp);
            }
        };

        const float trueDir[3] = {0.0f, 0.0f, -1.0f};
        const SfValveEyeUsercal poisCalL{{-6.02f, 16.38f, 2.83f}, 1.048f};
        const SfValveEyeUsercal poisCalR{{-2.30f, 12.16f, 2.63f}, 1.077f};
        float poisL[3]{}, poisR[3]{};
        CHECK(sfApplyValveUsercal(trueDir, poisCalL, poisL));
        CHECK(sfApplyValveUsercal(trueDir, poisCalR, poisR));
        writeMmapSnap(10u, poisL, poisR, poisL, poisR, 1.0f, 1.0f, 0.0002f);

        setenv("SF_VR_EYETRACKING_LOG", logFile.c_str(), 1);
        setenv("SF_VR_EYE_SERVER_MMAP", mmapFile.c_str(), 1);
        OpenVrRuntime rt;
        std::string rtErr;
        CHECK(rt.load(mockSo, rtErr));
        CHECK(rt.init(ovr::VRApplication_Background, rtErr));
        {
            rt.setHudTabVisible(true);  // Simulate SRL Dashboard HUD open during VR session
            TrustedGazeObservation vrObs{};
            CHECK(rt.sampleTrustedEyeGaze(vrObs));
            CHECK(vrObs.valid);
            CHECK(vrObs.independentRaw);
            CHECK_EQ(vrObs.calibEpoch, 1u);
            CHECK_NEAR(vrObs.protectionMarginDeg, 1.0f, 1e-4);
            CHECK(vrObs.valveDiscrepancyDeg > 10.0f);  // Valve was poisoned ~15 deg, SRL stayed dead-center!
            CHECK_NEAR(vrObs.headDir[0][0], 0.0f, 2e-3);
            CHECK_NEAR(vrObs.headDir[0][1], 0.0f, 2e-3);
            CHECK_NEAR(vrObs.headDir[1][0], 0.0f, 2e-3);
            CHECK_NEAR(vrObs.headDir[1][1], 0.0f, 2e-3);
            rt.setHudTabVisible(false);
        }

        // 5b. Reproduce LEGO Builder's Journey (1544360) monocular Right-eye Theater scenario:
        //     - `eyetracking.txt` has converged clean per-eye baseline `L=(-10.47, 0.98, 2.40) k=1.132`, `R=(-7.53, -0.70, 1.44) k=1.157`
        //     - Left eye occluded (`wL = 0.12 < 0.55`), Right eye tracked (`wR = 1.00`), saturated 15 Hz `dirVar = 0.010`!
        //     - Right eye looks down at bottom-third of the 4.20 m Theater screen (`targetUV = (0.62, 0.78)`):
        //       * `gazeGameUV` MUST land on `(0.62, 0.78)` within `< 0.002` (zero +10.8 deg upward shift, zero fake 2.5m Left-eye shift!)
        //       * `protectionMarginDeg` MUST stay bounded `<= 1.65 deg` (never `7.6..8.6 deg` 2x radius inflation!)
        setenv("SF_MOCK_THEATER_APPID", "1544360", 1);
        std::string logFile2 = td + "/eyetracking_lego.txt";
        put(logFile2, strfmt(
            "Thu Dec 31 2026 00:00:00.000000 [Info] - startup with PID=%d, cmd=/opt/steamvr/tools/eyetracking/bin/linuxarm64/eyetracking\n"
            "Thu Dec 31 2026 00:01:50.000000 [Info] - Usercal solve (5.0 ms): L rot (-10.47 0.98 2.40) deg k 1.132, R rot (-7.53 -0.70 1.44) deg k 1.157\n"
            "Thu Dec 31 2026 00:01:50.000100 [Info] - Usercal terms: click n 4 rms 2.10, stereo n 300 rms 1.98, overlay n 64 (0 trimmed) rms 1.55, vor n 48 rms 1.12 (deg)\n",
            selfPid));
        setenv("SF_VR_EYETRACKING_LOG", logFile2.c_str(), 1);
        // Right eye at `(+0.0315, 1.60, 0.0)` aiming at `(u=0.62, v_game=0.78)` -> `v_ov = 0.22` on 7.347x4.133m @ Z=-4.20m:
        const float targetX = -0.5f * 7.347f + 0.62f * 7.347f;
        const float targetY = (1.60f - 0.5f * 4.133f) + (1.0f - 0.78f) * 4.133f;
        float trueRightDir[3] = {targetX - 0.0315f, targetY - 1.60f, -4.20f};
        CHECK(sfNormalize3(trueRightDir));
        const float staleGarbageLeft[3] = {0.27f, -0.80f, -0.53f}; // Stale frozen Left eye (`wL = 0.12`)
        // Note: `startup` -> `(-10.47, -7.53)` arms `solveHoldFrames = 2` (`seq 23, 24`); `seq 25` evaluates live!
        writeMmapSnap(23u, staleGarbageLeft, trueRightDir, staleGarbageLeft, trueRightDir, 0.12f, 1.00f, 0.010f);
        TheaterOverlaySample thSamp{};
        (void)rt.sampleTheaterOverlay(1544360u, thSamp);
        writeMmapSnap(24u, staleGarbageLeft, trueRightDir, staleGarbageLeft, trueRightDir, 0.12f, 1.00f, 0.010f);
        (void)rt.sampleTheaterOverlay(1544360u, thSamp);
        writeMmapSnap(25u, staleGarbageLeft, trueRightDir, staleGarbageLeft, trueRightDir, 0.12f, 1.00f, 0.010f);

        CHECK(rt.sampleTheaterOverlay(1544360u, thSamp));
        CHECK(thSamp.gazeValid && thSamp.poseValid && thSamp.overlayVisible && thSamp.mappingValid);
        CHECK(!thSamp.eyeValid[0] && thSamp.eyeValid[1]);
        CHECK_NEAR(thSamp.gazeGameUV[0], 0.62f, 2e-3);
        CHECK_NEAR(thSamp.gazeGameUV[1], 0.78f, 2e-3);
        CHECK(thSamp.valveDiscrepancyDeg < 0.05f);
        CHECK(thSamp.protectionMarginDeg >= 1.0f && thSamp.protectionMarginDeg <= 1.65f);

        // Now append an off-gaze click-poisoning spike (`R = (-19.20, +6.40, -2.10) k=1.215, click rms 13.40`):
        // Valve's `calR` jumps >10 deg off target, while SRL's `gazeGameUV` stays locked on `(0.62, 0.78)`!
        const SfValveEyeUsercal cleanR{{-7.53f, -0.70f, 1.44f}, 1.157f};
        const SfValveEyeUsercal spikeR{{-19.20f, 6.40f, -2.10f}, 1.215f};
        float preRightDir[3]{}, spikedRightDir[3]{};
        CHECK(sfUndoValveUsercal(trueRightDir, cleanR, preRightDir));
        CHECK(sfApplyValveUsercal(preRightDir, spikeR, spikedRightDir));
        {
            FILE* fp = std::fopen(logFile2.c_str(), "ab");
            CHECK(fp != nullptr);
            const std::string spikeLines =
                "Thu Dec 31 2026 00:02:04.000000 [Info] - Usercal click accepted: L used (raw 28.1, corrected 16.1, sigma 1.5), R used (raw 27.1, corrected 18.8, sigma 2.1) (deg)\n"
                "Thu Dec 31 2026 00:02:04.001000 [Info] - Usercal solve (9.0 ms): L rot (-21.10 5.80 -3.10) deg k 1.220, R rot (-19.20 6.40 -2.10) deg k 1.215\n"
                "Thu Dec 31 2026 00:02:04.001100 [Info] - Usercal terms: click n 7 rms 13.40, stereo n 300 rms 2.35, overlay n 64 (4 trimmed) rms 2.40, vor n 48 rms 1.35 (deg)\n";
            if (fp) {
                CHECK(std::fwrite(spikeLines.data(), 1, spikeLines.size(), fp) == spikeLines.size());
                std::fflush(fp);
                std::fclose(fp);
            }
        }
        // Verify repeated polls of `seq 26` BOTH honor the exposure-cached `solveHoldActiveSeq_` (`isHeld == true`),
        // then advance past `seq 26, 27` -> `seq 28`!
        writeMmapSnap(26u, staleGarbageLeft, spikedRightDir, staleGarbageLeft, spikedRightDir, 0.12f, 1.00f, 0.010f);
        CHECK(rt.sampleTheaterOverlay(1544360u, thSamp) && thSamp.isHeld);
        CHECK(rt.sampleTheaterOverlay(1544360u, thSamp) && thSamp.isHeld); // Second poll of same seq MUST still hold!
        writeMmapSnap(27u, staleGarbageLeft, spikedRightDir, staleGarbageLeft, spikedRightDir, 0.12f, 1.00f, 0.010f);
        CHECK(rt.sampleTheaterOverlay(1544360u, thSamp) && thSamp.isHeld);
        writeMmapSnap(28u, staleGarbageLeft, spikedRightDir, staleGarbageLeft, spikedRightDir, 0.12f, 1.00f, 0.010f);
        CHECK(rt.sampleTheaterOverlay(1544360u, thSamp) && !thSamp.isHeld);
        CHECK_NEAR(thSamp.gazeGameUV[0], 0.62f, 2e-3);
        CHECK_NEAR(thSamp.gazeGameUV[1], 0.78f, 2e-3);
        CHECK(thSamp.valveDiscrepancyDeg > 10.0f);

        rt.shutdown();
        unsetenv("SF_MOCK_THEATER_APPID");
        unsetenv("SF_VR_EYETRACKING_LOG");
        unsetenv("SF_VR_EYE_SERVER_MMAP");
    }
}

static void testVrSceneVrsStagingAndUi() {
    std::string root = makeTempDir();
    HudPaths p = makeSteamTree(root);
    put(p.layerBuildDir + "/android/libXrApiLayer_SF_vr_upscale.so", "bionic");
    put(p.layerBuildDir + "/libXrApiLayer_SF_vr_upscale.so", "glibc");
    put(p.layerBuildDir + "/libsf_vr_openvr_upscale.so", "openvr_shim");
    put(p.layerBuildDir + "/libVkLayer_SF_vr_msrtss.so", "vk_msrtss");
    put(p.layerBuildDir + "/libVkLayer_SF_vr_compositor.so", "vk_comp");
    put(p.layerBuildDir + "/libVkLayer_SF_vr_flat_vrs.so", "vk_flat_and_scene_vrs");
    mkdirs(p.steamRoot + "/androidarm64");

    // Add a Proton OpenVR game (629730) and a Host OpenXR game (1592190) alongside Source HL2VR (658920)
    std::string sa = p.steamRoot + "/steamapps";
    put(sa + "/appmanifest_629730.acf",
        "\"AppState\"\n{\n\t\"appid\"\t\"629730\"\n\t\"name\"\t\"Blade and Sorcery\"\n\t\"installdir\"\t\"BladeAndSorcery\"\n}\n");
    mkdirs(sa + "/common/BladeAndSorcery/BladeAndSorcery_Data/Plugins/x86_64");
    put(sa + "/common/BladeAndSorcery/BladeAndSorcery.exe", "pe");
    put(sa + "/common/BladeAndSorcery/BladeAndSorcery_Data/Plugins/x86_64/openvr_api.dll", "dll");

    put(sa + "/appmanifest_1592190.acf",
        "\"AppState\"\n{\n\t\"appid\"\t\"1592190\"\n\t\"name\"\t\"BONELAB\"\n\t\"installdir\"\t\"BONELAB\"\n}\n");
    mkdirs(sa + "/common/BONELAB/BONELAB_Steam_Windows64_Data/Plugins/x86_64");
    put(sa + "/common/BONELAB/BONELAB_Steam_Windows64.exe", "pe");
    put(sa + "/common/BONELAB/BONELAB_Steam_Windows64_Data/Plugins/x86_64/openxr_loader.dll", "dll");

    StageResult sr = ensureLayersStaged(p);
    CHECK(sr.error.empty() && sr.flatVrsLayer);
    CHECK(fileExists(p.hostVulkanSceneVrsManifest()));
    std::string scJson = slurp(p.hostVulkanSceneVrsManifest());
    CHECK(scJson.find("VK_LAYER_SF_vr_scene_vrs") != std::string::npos);
    CHECK(scJson.find("SF_VR_ENABLE_SCENE_VRS") != std::string::npos);
    CHECK(scJson.find("SF_VR_ENABLE_FLAT_VRS") != std::string::npos);

    FakeBridge vr;
    FakeLaunchOptions lo;
    lo.opts[629730] = "-vrmode openvr %command%";
    lo.opts[1592190] = "%command%";

    FontAtlas font;
    font.loadBuiltin();
    Ui ui(font);
    HudApp app(p, &vr, &lo, /*asyncJobs=*/false);
    UiDriver d{ui, app};
    app.refreshGames();
    app.waitJobs();

    // 1. Proton OpenVR (629730): default scenevrs=0 omits SF_VR_ENABLE_SCENE_VRS=1;
    //    clicking Scene VRS `2x2 Bal` writes `scenevrs=1` AND injects `SF_VR_ENABLE_SCENE_VRS=1`;
    //    disabling Upscaler restores exact `-vrmode openvr %command%` (`--verify-stock` PASS)!
    app.selectApp(629730);
    app.setEnabled(true);
    app.waitJobs();
    d.frame();
    CHECK(lo.opts[629730].find("SF_VR_ENABLE_OPENVR=1") != std::string::npos);
    CHECK(lo.opts[629730].find("SF_VR_ENABLE_SCENE_VRS=1") == std::string::npos);
    CHECK(findWidget(ui, "game.scenevrs.1").w > 0);
    CHECK(d.click("game.scenevrs.1"));
    app.waitJobs();
    CHECK_EQ(parseLiveIni(slurp(p.liveHost(629730))).getExtraInt("scenevrs", 0), 1);
    CHECK(lo.opts[629730].find("SF_VR_ENABLE_SCENE_VRS=1") != std::string::npos);
    CHECK(d.click("game.scenevrs.0"));
    app.waitJobs();
    CHECK_EQ(parseLiveIni(slurp(p.liveHost(629730))).getExtraInt("scenevrs", 0), 0);
    CHECK(lo.opts[629730].find("SF_VR_ENABLE_SCENE_VRS=1") == std::string::npos);
    CHECK(d.click("game.scenevrs.2"));
    app.waitJobs();
    CHECK(lo.opts[629730].find("SF_VR_ENABLE_SCENE_VRS=1") != std::string::npos);
    app.setEnabled(false);
    app.waitJobs();
    CHECK_EQ(lo.opts[629730], std::string("-vrmode openvr %command%"));
    std::string stockRep;
    CHECK(verifyAppStockState(p, 629730, stockRep));

    // 2. Host OpenXR (1592190): `setSceneVrs(2)` injects `SF_VR_ENABLE_SCENE_VRS=1` + `STEAM_LAUNCH_WRAPPER_FDM=0` + `STEAM_LAUNCH_WRAPPER_RPO=0` and restores stock cleanly
    app.selectApp(1592190);
    app.setEnabled(true);
    app.waitJobs();
    app.setSceneVrs(2);
    app.waitJobs();
    CHECK(lo.opts[1592190].find("SF_VR_ENABLE_OPENXR=1 SF_VR_ENABLE_SCENE_VRS=1") != std::string::npos);
    CHECK(lo.opts[1592190].find("STEAM_LAUNCH_WRAPPER_FDM=0") != std::string::npos);
    CHECK(lo.opts[1592190].find("STEAM_LAUNCH_WRAPPER_RPO=0") != std::string::npos);
    app.setEnabled(false);
    app.waitJobs();
    CHECK_EQ(lo.opts[1592190], std::string("%command%"));
    CHECK(verifyAppStockState(p, 1592190, stockRep));

    // 3. User-provided stock `STEAM_LAUNCH_WRAPPER_RPO=0/1` and `STEAM_LAUNCH_WRAPPER_FDM=0/1` MUST NOT be
    //    misclassified as SRL markers: verifyAppStockState passes, disabled launches leave them untouched,
    //    and enabling + disabling SRL restores them 100% verbatim!
    for (const char* userRpo : {
             "STEAM_LAUNCH_WRAPPER_RPO=0 %command% -u0",
             "STEAM_LAUNCH_WRAPPER_RPO=1 %command% -u1",
             "STEAM_LAUNCH_WRAPPER_FDM=0 %command% -f0",
             "STEAM_LAUNCH_WRAPPER_FDM=1 %command% -f1",
         }) {
        CHECK(!hasAnySrlLaunchMarker(userRpo));
        lo.opts[1592190] = userRpo;
        mkdirs(p.steamRoot + "/userdata/12345/config");
        put(p.steamRoot + "/userdata/12345/config/localconfig.vdf",
            strfmt("\"UserLocalConfigStore\"\n{\n\t\"Software\"\n\t{\n\t\t\"Valve\"\n\t\t{\n\t\t\t\"Steam\"\n\t\t\t{\n"
                   "\t\t\t\t\"apps\"\n\t\t\t\t{\n\t\t\t\t\t\"1592190\"\n\t\t\t\t\t{\n\t\t\t\t\t\t\"LaunchOptions\"\t\t\"%s\"\n"
                   "\t\t\t\t\t}\n\t\t\t\t}\n\t\t\t}\n\t\t}\n\t}\n}\n",
                   userRpo));
        CHECK(verifyAppStockState(p, 1592190, stockRep));

        app.refreshGames();
        app.waitJobs();
        app.selectApp(1592190);
        d.now += 11000.0;
        d.frame();
        CHECK(d.click("game.launch"));
        app.waitJobs();
        CHECK_EQ(lo.opts[1592190], std::string(userRpo));

        app.setEnabled(true);
        app.waitJobs();
        CHECK(launchOptionsEnabled(lo.opts[1592190]));
        app.setEnabled(false);
        app.waitJobs();
        CHECK_EQ(lo.opts[1592190], std::string(userRpo));
        CHECK(verifyAppStockState(p, 1592190, stockRep));
    }

    // 4. Legacy already-enabled HostProton profile lacking `STEAM_LAUNCH_WRAPPER_RPO=0`:
    //    - MUST NOT write stale DB LaunchOptions to Steam when CEF batch retrieval fails (`failGetBatch = true`),
    //    - Automatically retries on `onShown` once CEF recovers, migrates in-place without clobbering concurrent
    //      UI DB settings (`setPerfOverlay`), and restores exact original stock LaunchOptions on disable!
    {
        ProfilesDb seedDb(p.profilesJson());
        seedDb.load();
        const std::string legacyLo =
            "SF_VR_ENABLE_OPENXR=1 SF_VR_ENABLE_SCENE_VRS=1 DISABLE_VULKAN_FDM_INJECTION_LAYER=1 "
            "SF_VR_DAEMON_SOCK=" + p.sockHost() + " SF_VR_LIVE_FILE=" + p.liveHost(1592190) +
            " SF_VR_TELEMETRY_FILE=" + p.telemetryHost(1592190) + " taskset -c 2-7 %command% -fpfc";
        seedDb.recordEnabled(1592190, "%command% -fpfc", legacyLo);
        CHECK(seedDb.save(nullptr));

        // User cleared LaunchOptions in Steam while CEF is temporarily offline on startup: MUST NOT overwrite!
        lo.opts[1592190] = "%command% -user-edited-while-offline";
        lo.failGetBatch = true;
        lo.setCalls = 0;
        HudApp migApp(p, &vr, &lo, /*asyncJobs=*/false);
        migApp.refreshGames();
        migApp.waitJobs();
        CHECK_EQ(lo.setCalls, 0);
        CHECK_EQ(lo.opts[1592190], std::string("%command% -user-edited-while-offline"));

        // Now CEF comes online with legacy SRL options, and UI also toggles perfOverlay before onShown retry:
        lo.opts[1592190] = legacyLo;
        lo.failGetBatch = false;
        migApp.setPerfOverlay(true);
        migApp.onShown(2500.0);
        migApp.waitJobs();
        CHECK(migApp.perfOverlayEnabled());
        CHECK(lo.opts[1592190].find("STEAM_LAUNCH_WRAPPER_FDM=0") != std::string::npos);
        CHECK(lo.opts[1592190].find("STEAM_LAUNCH_WRAPPER_RPO=0") != std::string::npos);
        CHECK(lo.opts[1592190].find("%command% -fpfc") != std::string::npos);

        ProfilesDb afterMig(p.profilesJson());
        afterMig.load();
        CHECK(afterMig.perfOverlay(false));

        migApp.selectApp(1592190);
        migApp.setEnabled(false);
        migApp.waitJobs();
        CHECK_EQ(lo.opts[1592190], std::string("%command% -fpfc"));
    }
}

static void testBugReportPrivacyAndRecovery() {
    std::string root = makeTempDir();
    HudPaths p = makeSteamTree(root);
    p.downloadsDir = root + "/Downloads";

    // Seed synthetic sensitive user data across Steam config, userdata, and logs
    mkdirs(p.steamRoot + "/config");
    put(p.steamRoot + "/config/loginusers.vdf",
        "\"users\"\n{\n\t\"76561198098765432\"\n\t{\n"
        "\t\t\"AccountName\"\t\t\"secret_steam_login\"\n"
        "\t\t\"PersonaName\"\t\t\"GlebSecretProfile\"\n"
        "\t}\n}\n");
    mkdirs(p.steamRoot + "/userdata/138500004/config");
    put(p.steamRoot + "/userdata/138500004/config/localconfig.vdf",
        "\"UserLocalConfigStore\"\n{\n\t\"apps\"\n\t{\n\t\t\"438100\"\n\t\t{\n"
        "\t\t\t\"LaunchOptions\"\t\t\"SF_VR_ENABLE_OPENXR=1 %command%\"\n"
        "\t\t}\n\t}\n}\n");
    mkdirs(p.steamRoot + "/logs");
    put(p.steamRoot + "/config/steamvr.vrsettings",
        "{\n  \"HMDSerialNumber\" : \"FPRAH63400608\",\n"
        "  \"steam.app.885000\" : {\n    \"resolutionOverride\" : 3408,\n    \"preferredRefreshRate\" : 120.0\n  }\n}\n");
    put(p.steamRoot + "/logs/vrcompositor.txt",
        "HMD Serial: LHR-9A8B7C6D deckard=FPRAH63400608 connected for user 76561198098765432 ([U:1:138500004]) STEAM_0:0:69250002\n"
        "Machine ID: 85f298965c214c0fa9a59c662e026910\n"
        "Client path /home/alice_private/.local/share/Steam/userdata/138500004/config\n"
        "AccountName: john smith PersonaName=\"GlebSecretProfile\" backup=GlebSecretProfile_backup email=secret.user@example.com\n"
        "WiFi: starting connection 'Smith Family WiFi' added 'ssid' value 'Smith Family WiFi' (SSID='Smith Family WiFi' freq=5180)\n"
        "Peer IP 192.168.50.77 with address 192.168.1.23. IPv6 [2602:801:f007:100::a2fe:c108]:80 local 127.0.0.1:8080\n"
        "MAC aa:bb:cc:11:22:33 BlueZ /org/bluez/hci0/dev_DE_AD_BE_EF_12_34\n"
        "Authorization: Bearer eyJhbGciOiJIUzI1NiJ9.supersecret\n"
        "Authorization: Basic dXNlcjpzZWNyZXRwYXNz https://api.steampowered.com/x?access_token=tok_998877&appid=438100\n"
        "Unit systemd-coredump@1-15065-0.service Vulkan 1.4.303 finished for AppID 438100\n");
    // Forbidden files that MUST NEVER be included in the zip
    put(p.steamRoot + "/logs/remote_connections.txt", "198.51.100.9");
    put(p.steamRoot + "/logs/steamui_login.txt", "login_secret");

    // 1. Explicit startup check: even if toolkit_profiles.json was tampered with `bug_report_active: true`,
    //    HudApp startup MUST force it OFF both in memory and on disk!
    {
        ProfilesDb seed(p.profilesJson());
        seed.load();
        seed.setBugReportActive(true);
        CHECK(seed.save(nullptr));
    }

    FakeBridge vr;
    FakeLaunchOptions lo;
    FontAtlas font;
    font.loadBuiltin();
    Ui ui(font);
    setenv("SF_VR_HUD_SKIP_SYS_CMDS", "1", 1);

    HudApp app(p, &vr, &lo, /*asyncJobs=*/false);
    app.setBugReportSkipSystemCommandsForTest(true);
    CHECK(app.startupBugReportVerifiedOff());
    CHECK(!app.bugReportActive());
    {
        ProfilesDb checkOff(p.profilesJson());
        checkOff.load();
        CHECK(!checkOff.bugReportActive(false));
    }

    // 2. Settings UI layout + click Start -> 1 Hz telemetry sampling -> click Stop & Save -> scrubbed .zip in Downloads!
    UiDriver d{ui, app};
    app.refreshGames();
    app.waitJobs();
    app.selectApp(438100);
    app.setSettingsOpen(true);
    d.frame();
    Rect bugBtn = findWidget(ui, "settings.bugreport");
    Rect bugInfo = findWidget(ui, "settings.bugreport.info");
    Rect updBtn = findWidget(ui, "settings.check_update");
    CHECK(bugBtn.w > 120.0f && bugBtn.h >= 40.0f);
    CHECK(bugInfo.w > 150.0f);
    CHECK(updBtn.bottom() <= 800.0f);  // Fits cleanly inside 1280x800 without clipping!

    CHECK(d.click("settings.bugreport"));  // Start!
    CHECK(app.bugReportActive());
    CHECK(fileExists(p.bugReportSessionJson()));
    CHECK_NEAR(app.bugReportRemainingSec(d.now), 300.0, 1.0);

    vr.active = 438100;
    vr.activePid = static_cast<uint32_t>(getpid());
    vr.simPresents += 110;
    vr.simReprojected += 22;  // 20.0% reprojection rate!
    vr.simGpuMs = 6.25f;
    d.now += 1100.0;
    app.pollBackgroundAffinity(d.now);
    vr.simPresents += 110;
    vr.simReprojected += 22;
    d.now += 1100.0;
    app.pollBackgroundAffinity(d.now);
    app.waitJobs();
    d.frame();

    // Concurrent CLI --bugreport using per-PID bugReportStagingOverride MUST NOT touch HUD's active staging!
    {
        HudPaths cliPaths = p;
        cliPaths.bugReportStagingOverride = p.sharedHost() + "/bugreport_cli_77777";
        cliPaths.downloadsDir = root + "/CliDownloads";
        BugReportBuildOptions cliOpts{};
        cliOpts.paths = cliPaths;
        cliOpts.reason = "cli_snapshot";
        cliOpts.selectedAppId = 438100;
        cliOpts.skipSystemCommands = true;
        BugReportResult cliRes = finalizeBugReportZip(cliOpts);
        CHECK(cliRes.ok);
        CHECK(fileExists(p.bugReportSessionJson()));  // HUD session.json untouched!
    }

    CHECK(d.click("settings.bugreport"));  // Stop & Save!
    app.waitJobs();
    CHECK(!app.bugReportActive());
    CHECK(!isDir(p.bugReportStagingDir()));
    CHECK(!app.lastBugReportZip().empty());
    CHECK(startsWith(app.lastBugReportZip(), p.downloadsDir));
    CHECK(fileExists(app.lastBugReportZip()));

    std::map<std::string, std::string> zfiles;
    std::string zerr;
    CHECK(readZipArchiveEntries(app.lastBugReportZip(), zfiles, &zerr));
    CHECK(zfiles.count("manifest.json") == 1);
    CHECK(zfiles.count("README_REPORT.txt") == 1);
    CHECK(zfiles.count("telemetry/telemetry_timeseries.jsonl") == 1);
    CHECK(zfiles.count("telemetry/telemetry_summary.json") == 1);
    CHECK(zfiles.count("steamvr_and_steam_logs/vrcompositor.txt") == 1);
    // Forbidden auth/network logs & loginusers.vdf MUST NEVER appear in the archive!
    for (const auto& kv : zfiles) {
        CHECK(kv.first.find("loginusers.vdf") == std::string::npos);
        CHECK(kv.first.find("remote_connections.txt") == std::string::npos);
        CHECK(kv.first.find("steamui_login.txt") == std::string::npos);
        // Zero raw PII anywhere in any archived file!
        CHECK(kv.second.find("76561198098765432") == std::string::npos);
        CHECK(kv.second.find("138500004") == std::string::npos);
        CHECK(kv.second.find("69250002") == std::string::npos);
        CHECK(kv.second.find("secret_steam_login") == std::string::npos);
        CHECK(kv.second.find("john smith") == std::string::npos);
        CHECK(kv.second.find("GlebSecretProfile") == std::string::npos);
        CHECK(kv.second.find("Smith Family WiFi") == std::string::npos);
        CHECK(kv.second.find("LHR-9A8B7C6D") == std::string::npos);
        CHECK(kv.second.find("FPRAH63400608") == std::string::npos);
        CHECK(kv.second.find("85f298965c214c0fa9a59c662e026910") == std::string::npos);
        CHECK(kv.second.find("alice_private") == std::string::npos);
        CHECK(kv.second.find("secret.user@example.com") == std::string::npos);
        CHECK(kv.second.find("192.168.50.77") == std::string::npos);
        CHECK(kv.second.find("192.168.1.23") == std::string::npos);
        CHECK(kv.second.find("2602:801:f007:100::a2fe:c108") == std::string::npos);
        CHECK(kv.second.find("aa:bb:cc:11:22:33") == std::string::npos);
        CHECK(kv.second.find("DE_AD_BE_EF_12_34") == std::string::npos);
        CHECK(kv.second.find("eyJhbGciOiJIUzI1NiJ9") == std::string::npos);
        CHECK(kv.second.find("dXNlcjpzZWNyZXRwYXNz") == std::string::npos);
        CHECK(kv.second.find("tok_998877") == std::string::npos);
    }
    // Verify technical identifiers (systemd @instance.service, 127.0.0.1, Vulkan 1.4.303, AppID 438100)
    // AND non-zero reprojection rate (20.0%) stayed intact!
    const std::string& scrubbedComp = zfiles["steamvr_and_steam_logs/vrcompositor.txt"];
    CHECK(scrubbedComp.find("systemd-coredump@1-15065-0.service") != std::string::npos);
    CHECK(scrubbedComp.find("127.0.0.1:8080") != std::string::npos);
    CHECK(scrubbedComp.find("1.4.303") != std::string::npos);
    CHECK(scrubbedComp.find("AppID 438100") != std::string::npos);
    Json telemSum;
    CHECK(Json::parse(zfiles["telemetry/telemetry_summary.json"], telemSum));
    CHECK_NEAR(telemSum.get("fps").get("median").asNumber(0.0), 100.0, 2.0);
    CHECK_NEAR(telemSum.get("reproj_pct").get("median").asNumber(0.0), 20.0, 1.0);

    // 3. Hard 5-minute (300 s) background auto-stop limit!
    d.frame();
    CHECK(d.click("settings.bugreport"));  // Start again
    CHECK(app.bugReportActive());
    d.now += 299000.0;  // 299s -> still active
    app.pollBackgroundAffinity(d.now);
    CHECK(app.bugReportActive());
    d.now += 1500.0;    // 300.5s -> auto-stops even while HUD is hidden!
    app.pollBackgroundAffinity(d.now);
    app.waitJobs();
    CHECK(!app.bugReportActive());
    CHECK(!isDir(p.bugReportStagingDir()));
    std::map<std::string, std::string> autoFiles;
    CHECK(readZipArchiveEntries(app.lastBugReportZip(), autoFiles, &zerr));
    Json autoManifest;
    CHECK(Json::parse(autoFiles["manifest.json"], autoManifest));
    CHECK_EQ(autoManifest.get("reason").asString(), std::string("auto_5min_limit"));

    // 4. Crash / OS-reboot self-healing recovery on next startup (while keeping bugReportActive OFF!):
    BugReportSessionMeta simCrash{};
    CHECK(startBugReportSession(p, 438100, 438100, "v0.1.0-test", simCrash));
    // Simulate a different OS boot_id from before a hard crash/reboot
    put(p.bugReportSessionJson(),
        "{\n"
        "  \"schema\": 1,\n"
        "  \"started_epoch\": 1798650000,\n"
        "  \"deadline_epoch\": 1798650300,\n"
        "  \"owner_pid\": 999999,\n"
        "  \"boot_id\": \"00000000-1111-2222-3333-crashedbootid\",\n"
        "  \"selected_appid\": 438100,\n"
        "  \"initial_active_appid\": 438100,\n"
        "  \"app_version\": \"v0.1.0-test\"\n"
        "}\n");
    BugReportSamplePoint preCrashPt{};
    preCrashPt.tElapsedSec = 4.0;
    preCrashPt.wallEpoch = 1798650004ULL;
    preCrashPt.activeAppId = 438100;
    preCrashPt.fps = 120.0;
    CHECK(appendBugReportSample(p, preCrashPt));
    put(p.bugReportStagingDir() + "/proc_438100_14865.txt", "pre-crash maps for user 76561198098765432\n");

    HudApp rebootedApp(p, &vr, &lo, /*asyncJobs=*/false);
    CHECK(rebootedApp.startupBugReportVerifiedOff());
    CHECK(!rebootedApp.bugReportActive());  // Explicitly OFF on startup even during crash recovery!
    rebootedApp.waitJobs();
    CHECK(rebootedApp.lastBugReportRecovered());
    CHECK(!isDir(p.bugReportStagingDir()));
    CHECK(endsWith(rebootedApp.lastBugReportZip(), "-recovered.zip"));
    std::map<std::string, std::string> recFiles;
    CHECK(readZipArchiveEntries(rebootedApp.lastBugReportZip(), recFiles, &zerr));
    Json recManifest;
    CHECK(Json::parse(recFiles["manifest.json"], recManifest));
    CHECK_EQ(recManifest.get("reason").asString(), std::string("crash_recovered"));
    CHECK(recManifest.get("recovered_after_crash").asBool());
    CHECK(recManifest.get("os_boot_id_changed").asBool());
    CHECK(recFiles.count("telemetry/telemetry_timeseries.jsonl") == 1);
    CHECK(recFiles.count("game_diagnostics/proc_438100_14865.txt") == 1);
    CHECK(recFiles["game_diagnostics/proc_438100_14865.txt"].find("76561198098765432") == std::string::npos);

    unsetenv("SF_VR_HUD_SKIP_SYS_CMDS");
}

static void testBeatSaberSettingsAdapter() {
    std::string root = makeTempDir();
    HudPaths p = makeSteamTree(root);
    // Stage layer artifacts so HudApp::setEnabled(true) succeeds end-to-end
    mkdirs(p.layerBuildDir + "/host");
    mkdirs(p.layerBuildDir + "/android");
    put(p.layerBuildDir + "/host/" + kLayerSoName, "hostso");
    put(p.layerBuildDir + "/android/" + kLayerSoName, "androidso");
    put(p.layerBuildDir + "/host/" + kOpenVrShimSoName, "ovrs");
    put(p.layerBuildDir + "/host/" + kVkCompositorSoName, "comp");
    put(p.layerBuildDir + "/host/" + kVkMsrtssSoName, "msrtss");
    put(p.layerBuildDir + "/host/" + kVkFlatVrsSoName, "flatvrs");

    // Register Beat Saber (620980, Unity Proton OpenXR) + Proton compatdata `settings.ini`
    put(p.steamRoot + "/steamapps/appmanifest_620980.acf", acf(620980, "Beat Saber", "Beat Saber"));
    std::string bsInstall = p.steamRoot + "/steamapps/common/Beat Saber";
    mkdirs(bsInstall + "/Beat Saber_Data/Plugins/x86_64");
    put(bsInstall + "/UnityPlayer.dll", "PE");
    put(bsInstall + "/Beat Saber_Data/Plugins/x86_64/openxr_loader.dll", "PE");

    std::string iniDir = p.steamRoot +
                         "/steamapps/compatdata/620980/pfx/drive_c/users/steamuser/AppData/LocalLow/Hyperbolic Magnetism/Beat Saber";
    mkdirs(iniDir);
    std::string iniPath = iniDir + "/settings.ini";
    std::string stockIni =
        "version=3.1.0\r\n"
        "audio.volume=0.85\r\n"
        "quality.anti_aliasing_level=4\r\n"
        "quality.vr_resolution_scale=1.2\r\n"
        "quality.menu_vr_resolution_scale_multiplier=1.2\r\n"
        "quality.mirror=low\r\n"
        "room.center.y=0.12\r\n";
    put(iniPath, stockIni);
    put(iniPath + ".bak", "game_owned_bak=1\r\n");

    std::string stockRep;
    CHECK(verifyAppStockState(p, 620980, stockRep));
    CHECK_EQ(findBeatSaberSettingsIni(p.steamRoot, bsInstall), iniPath);

    FakeBridge vr;
    FakeLaunchOptions lo;
    FontAtlas font;
    font.loadBuiltin();
    Ui ui(font);
    HudApp app(p, &vr, &lo, /*asyncJobs=*/false);
    UiDriver d{ui, app};
    app.refreshGames();
    app.waitJobs();
    app.selectApp(620980);
    bool foundBsBoost = false;
    for (const GameInfo& gi : app.games()) {
        if (gi.appid == 620980) foundBsBoost = gi.supportsBoostCfg;
    }
    CHECK(foundBsBoost);
    d.frame();
    CHECK(findWidget(ui, "game.boost.0").w > 0);
    CHECK(findWidget(ui, "game.boost.1").w > 0);
    CHECK(findWidget(ui, "game.boost.2").w > 0);
    CHECK(findWidget(ui, "game.boost.3").w <= 0);  // Beat Saber shows Off/Perf/Bal (no Source-only Qual)

    // Enable SRL for Beat Saber -> enables Boost Perf (`mirror=off`, `MSAA=OFF`), `--customSettings`, `FEX_PROFILESTATS=0`
    app.setEnabled(true);
    app.waitJobs();
    CHECK(lo.opts[620980].find("--customSettings") != std::string::npos);
    CHECK(lo.opts[620980].find("FEX_PROFILESTATS=0") != std::string::npos);
    CHECK(lo.opts[620980].find("SF_VR_ENGINE_PROFILE=unity") != std::string::npos);
    CHECK_EQ(stripSrlLaunchOptions(lo.opts[620980]), std::string(""));
    CHECK(fileExists(iniPath + ".srl_backup"));
    CHECK_EQ(slurp(iniPath + ".bak"), std::string("game_owned_bak=1\r\n"));
    std::string enabledIni = slurp(iniPath);
    CHECK(enabledIni.find("quality.anti_aliasing_level=1\r\n") != std::string::npos);
    CHECK(enabledIni.find("quality.vr_resolution_scale=1\r\n") != std::string::npos);
    CHECK(enabledIni.find("quality.menu_vr_resolution_scale_multiplier=1\r\n") != std::string::npos);
    CHECK(enabledIni.find("quality.mirror=off\r\n") != std::string::npos);
    CHECK(enabledIni.find("audio.volume=0.85\r\n") != std::string::npos);
    CHECK(!verifyAppStockState(p, 620980, stockRep));
    CHECK(stockRep.find("Beat Saber SRL settings backup") != std::string::npos);

    // Switch across Quality (`2160->3024 2-Pass + 90 Hz + 2x MSAA`), Balanced (`2160 + 120 Hz + MSAA OFF`),
    // and Performance (`1728 + 144 Hz + MSAA OFF`):
    app.applyPreset(2);  // Beat Saber 90 Hz Quality (`2160->3024` 2-Pass Crisp, `msaa=2`, `Boost=Qual`)
    app.waitJobs();
    CHECK_EQ(app.matchingPreset(), 2);
    CHECK_EQ(vr.settings["steam.app.620980/preferredRefreshRate"], 90);
    CHECK_EQ(vr.settings["steam.app.620980/resolutionOverride"], 3024);
    CHECK_EQ(vr.settings["steam.app.620980/sharpeningOverride"], 2);
    CHECK_EQ(readLiveConfig(p, 620980).mode, std::string("crisp"));
    CHECK_EQ(readLiveConfig(p, 620980).renderPx, 2160);
    CHECK_EQ(readLiveConfig(p, 620980).getExtraInt("compfuse", 1), 0);
    CHECK_EQ(readLiveConfig(p, 620980).getExtraInt("msaa", 0), 2);
    CHECK(slurp(iniPath).find("quality.anti_aliasing_level=2\r\n") != std::string::npos);
    CHECK(slurp(iniPath).find("quality.mirror=off\r\n") != std::string::npos);

    app.applyPreset(1);  // Beat Saber 120 Hz Balanced (`render_px=2160`, `msaa=1`, reuses `Boost=Perf`)
    app.waitJobs();
    CHECK_EQ(app.matchingPreset(), 1);
    CHECK_EQ(vr.settings["steam.app.620980/preferredRefreshRate"], 120);
    CHECK_EQ(vr.settings["steam.app.620980/resolutionOverride"], 3024);
    CHECK_EQ(vr.settings["steam.app.620980/sharpeningOverride"], 1);
    CHECK_EQ(readLiveConfig(p, 620980).renderPx, 2160);
    CHECK_EQ(readLiveConfig(p, 620980).getExtraInt("msaa", 0), 1);
    CHECK(slurp(iniPath).find("quality.anti_aliasing_level=1\r\n") != std::string::npos);
    CHECK(slurp(iniPath).find("quality.mirror=off\r\n") != std::string::npos);

    // Toggling `Boost -> Off` while SRL upscale stays enabled must restore Beat Saber's stock `settings.ini`
    // AND drop `--customSettings` from LaunchOptions while keeping `SF_VR_ENABLE_OPENXR=1`!
    app.setGameBoostPreset(GameBoostPreset::Off);
    app.waitJobs();
    CHECK_EQ(app.matchingPreset(), -1);
    CHECK(!fileExists(iniPath + ".srl_backup"));
    CHECK(lo.opts[620980].find("SF_VR_ENABLE_OPENXR=1") != std::string::npos);
    CHECK(lo.opts[620980].find("--customSettings") == std::string::npos);
    CHECK(slurp(iniPath).find("quality.mirror=low\r\n") != std::string::npos);
    CHECK(slurp(iniPath).find("quality.anti_aliasing_level=4\r\n") != std::string::npos);

    // Clicking Performance (`144 Hz`) re-enables `Boost = Perf` (`msaa=1`, `mirror=off`, `--customSettings`)!
    app.applyPreset(0);
    app.waitJobs();
    CHECK_EQ(app.matchingPreset(), 0);
    CHECK(lo.opts[620980].find("--customSettings") != std::string::npos);
    CHECK_EQ(vr.settings["steam.app.620980/preferredRefreshRate"], 144);
    CHECK_EQ(readLiveConfig(p, 620980).getExtraInt("msaa", 0), 1);
    CHECK(slurp(iniPath).find("quality.anti_aliasing_level=1\r\n") != std::string::npos);
    CHECK(slurp(iniPath).find("quality.mirror=off\r\n") != std::string::npos);

    // Simulate user changing audio & room calibration in-game while SRL is enabled, plus incremental backup upgrade:
    put(iniPath + ".srl_backup",
        "# Managed by sf_vr_hud (Beat Saber stock backup)\n"
        "present.quality.vr_resolution_scale=1.2\n"
        "present.quality.menu_vr_resolution_scale_multiplier=1.2\n"
        "present.quality.anti_aliasing_level=4\n");
    put(iniPath,
        "version=3.1.0\r\n"
        "audio.volume=0.55\r\n"
        "quality.anti_aliasing_level=2\r\n"
        "quality.vr_resolution_scale=1\r\n"
        "quality.menu_vr_resolution_scale_multiplier=1\r\n"
        "quality.mirror=low\r\n"
        "room.center.y=-0.05\r\n");
    CHECK(applyBeatSaberBoostPreset(p.steamRoot, bsInstall, GameBoostPreset::Perf, nullptr));
    CHECK(slurp(iniPath).find("quality.anti_aliasing_level=1\r\n") != std::string::npos);
    CHECK(slurp(iniPath).find("quality.mirror=off\r\n") != std::string::npos);

    // Disable SRL -> restores original `4 / 1.2 / 1.2 / low` while preserving user's new `audio.volume=0.55` & `room.center.y=-0.05`!
    app.setEnabled(false);
    app.waitJobs();
    CHECK(!fileExists(iniPath + ".srl_backup"));
    std::string restoredIni = slurp(iniPath);
    CHECK(restoredIni.find("quality.anti_aliasing_level=4\r\n") != std::string::npos);
    CHECK(restoredIni.find("quality.vr_resolution_scale=1.2\r\n") != std::string::npos);
    CHECK(restoredIni.find("quality.menu_vr_resolution_scale_multiplier=1.2\r\n") != std::string::npos);
    CHECK(restoredIni.find("quality.mirror=low\r\n") != std::string::npos);
    CHECK(restoredIni.find("audio.volume=0.55\r\n") != std::string::npos);
    CHECK(restoredIni.find("room.center.y=-0.05\r\n") != std::string::npos);
    CHECK(verifyAppStockState(p, 620980, stockRep));

    // Verify disabling via TWO-step `Boost Off -> Enable upscale Off` WHILE Beat Saber is actively running,
    // AND `tickPerfOverlay` polling `vr.active = 0` BEFORE `onSceneChanged`, still preserves the pending
    // stock backup (`bs_exit_restore_620980.ini`) and restores `4 / 1.2 / 1.2 / low` after `OnApplicationQuit`:
    app.setEnabled(true);
    app.waitJobs();
    vr.active = 620980;
    vr.activePid = 4242;
    app.onSceneChanged(1000.0);
    app.setGameBoostPreset(GameBoostPreset::Off);  // Step 1: Boost Off unlinks `.srl_backup` & saves pending exit backup
    app.waitJobs();
    app.setEnabled(false);                         // Step 2: Enable upscale Off MUST NOT clobber pending exit backup with ""!
    app.waitJobs();
    CHECK(verifyAppStockState(p, 620980, stockRep));
    // Simulate Beat Saber flushing its in-memory `(1, 1, 1, off)` on exit, observed first by Perf HUD (`tickPerfOverlay`):
    put(iniPath,
        "version=3.1.0\r\n"
        "audio.volume=0.55\r\n"
        "quality.anti_aliasing_level=1\r\n"
        "quality.vr_resolution_scale=1\r\n"
        "quality.menu_vr_resolution_scale_multiplier=1\r\n"
        "quality.mirror=off\r\n"
        "room.center.y=-0.05\r\n");
    vr.active = 0;
    vr.activePid = 0;
    app.tickPerfOverlay(2000.0, true);
    app.onSceneChanged(2100.0);
    app.waitJobs();
    std::string postExitIni = slurp(iniPath);
    CHECK(postExitIni.find("quality.anti_aliasing_level=4\r\n") != std::string::npos);
    CHECK(postExitIni.find("quality.vr_resolution_scale=1.2\r\n") != std::string::npos);
    CHECK(postExitIni.find("quality.menu_vr_resolution_scale_multiplier=1.2\r\n") != std::string::npos);
    CHECK(postExitIni.find("quality.mirror=low\r\n") != std::string::npos);
    CHECK(!fileExists(p.sharedHost() + "/bs_exit_restore_620980.ini"));
    CHECK(verifyAppStockState(p, 620980, stockRep));

    // Verify external CLI `restoreAllAppsToStock` while `HudApp` STILL has Beat Saber cached as enabled
    // and `vr.active == 620980` NEVER overwrites stock backup when Beat Saber subsequently exits:
    app.setEnabled(true);
    app.waitJobs();
    vr.active = 620980;
    vr.activePid = 4242;
    app.onSceneChanged(3000.0);
    std::string extRestoreRep;
    CHECK(restoreAllAppsToStock(p, &vr, &lo, extRestoreRep));
    CHECK(fileExists(p.sharedHost() + "/bs_exit_restore_620980.ini"));
    // Simulate Beat Saber flushing SRL values on exit while `app`'s in-memory `games_` cache is still stale (`enabled=true`)!
    put(iniPath,
        "version=3.1.0\r\n"
        "audio.volume=0.55\r\n"
        "quality.anti_aliasing_level=1\r\n"
        "quality.vr_resolution_scale=1\r\n"
        "quality.menu_vr_resolution_scale_multiplier=1\r\n"
        "quality.mirror=off\r\n"
        "room.center.y=-0.05\r\n");
    vr.active = 0;
    vr.activePid = 0;
    app.onSceneChanged(3500.0);
    app.waitJobs();
    std::string extPostExitIni = slurp(iniPath);
    CHECK(extPostExitIni.find("quality.anti_aliasing_level=4\r\n") != std::string::npos);
    CHECK(extPostExitIni.find("quality.vr_resolution_scale=1.2\r\n") != std::string::npos);
    CHECK(extPostExitIni.find("quality.menu_vr_resolution_scale_multiplier=1.2\r\n") != std::string::npos);
    CHECK(extPostExitIni.find("quality.mirror=low\r\n") != std::string::npos);
    CHECK(!fileExists(iniPath + ".srl_backup"));
    CHECK(!fileExists(p.sharedHost() + "/bs_exit_restore_620980.ini"));
    CHECK(verifyAppStockState(p, 620980, stockRep));

    // Verify `refreshGames()` NEVER silently turns Boost back ON if the user explicitly chose `Boost Off`
    // and Steam CEF still had a leftover `--customSettings` from an earlier failed update:
    app.refreshGames();
    app.waitJobs();
    app.setEnabled(true);
    app.waitJobs();
    app.setGameBoostPreset(GameBoostPreset::Off);
    app.waitJobs();
    lo.opts[620980] += " --customSettings";  // simulate stale CEF flag
    app.refreshGames();
    app.waitJobs();
    CHECK(lo.opts[620980].find("--customSettings") == std::string::npos);
    CHECK(!fileExists(iniPath + ".srl_backup"));
    app.setEnabled(false);
    app.waitJobs();
    CHECK(verifyAppStockState(p, 620980, stockRep));
}

int main() {
    struct {
        const char* name;
        void (*fn)();
    } tests[] = {
        {"json", testJson},
        {"live_config", testLiveConfig},
        {"discovery", testDiscovery},
        {"launch_options_profiles", testLaunchOptionsAndProfiles},
        {"layer_staging", testStaging},
        {"telemetry", testTelemetry},
        {"steam_cdp", testCdp},
        {"hud_app_ui", testHudApp},
        {"review_regressions", testReviewRegressions},
        {"library_scroll_drag", testScrollAndDrag},
        {"font_draw", testFontAndDraw},
        {"png_manifest", testPngAndManifest},
        {"openvr_min", testOpenVrMin},
        {"isolation_lease_verify_stock", testIsolationLeaseAndVerifyStock},
        {"flat_theater_vrs", testFlatTheaterSessionAndUi},
        {"library_recency_favorites", testLibraryRecencyAndFavorites},
        {"theater_geometry_reset", testTheaterGeometryAndReset},
        {"settings_autostart_updater", testSettingsAutoStartUnloadAndUpdater},
        {"eyetracking_log_unpoison", testEyeTrackingLogUsercalUnpoison},
        {"vr_scene_vrs_staging_ui", testVrSceneVrsStagingAndUi},
        {"bugreport_privacy_recovery", testBugReportPrivacyAndRecovery},
        {"beatsaber_settings_adapter", testBeatSaberSettingsAdapter},
    };
    for (auto& t : tests) {
        int before = gFailures;
        t.fn();
        std::printf("%-26s %s\n", t.name, gFailures == before ? "ok" : "FAILED");
    }
    for (const std::string& td : gTempDirs) {
        if (td.rfind("/tmp/sf_vr_hud_test.", 0) == 0) {
            std::error_code ec;
            std::filesystem::remove_all(td, ec);
        }
    }
    std::printf("%d checks, %d failures\n", gChecks, gFailures);
    return gFailures ? 1 : 0;
}
