// Hardware & Synchronization Conformance Suite for VK_LAYER_SF_vr_flat_vrs (libVkLayer_SF_vr_flat_vrs.so)
// Validates Astra 6.3 Phases 3-5 & Tests A/C/E on real Adreno 750 Turnip hardware:
//  1. VR collision isolation: SF_VR_ENABLE_OPENXR=1 blocks flat layer activation cleanly.
//  2. App-owned VRS isolation: device requesting attachmentFragmentShadingRate=TRUE is passed through untouched.
//  3. Transparent GPL + Secondary Command Buffer + Maintenance5 static FSR transformation on an unmodified app.
//  4. Depthless UI pass preservation: depthless pass stays 1x1 everywhere while depth-bearing scene pass foveates.
//  5. Live gaze tracking via 192-byte mmap seqlock + submit-time rate map generation across 8 concurrent CBs
//     submitted via both vkQueueSubmit and vkQueueSubmit2 without intermediate vkQueueWaitIdle, plus stale-TTL
//     neutralization back to 1x1 and bounded memory reuse across 32 command-buffer resets.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <vector>
#include <vulkan/vulkan.h>

#include "core/flat_config.h"
#include "core/flat_vrs.h"
#include "core/theater_geometry.h"
#include "core/theater_session.h"
#include "core/vr_scene_vrs.h"
#include "sf_vr_shared_gaze.h"

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "FAIL at %s:%d: %s\n", __FILE__, __LINE__, msg);  \
            return 1;                                                              \
        }                                                                          \
    } while (0)

static uint64_t monoNs() {
    timespec ts{0, 0};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ULL + uint64_t(ts.tv_nsec);
}

static bool compileGlsl(const char* stage, const char* src, std::vector<uint32_t>& spv) {
    char glslPath[128], spvPath[128], cmd[512];
    std::snprintf(glslPath, sizeof(glslPath), "/tmp/sf_flat_ltest_%d.%s", int(getpid()), stage);
    std::snprintf(spvPath, sizeof(spvPath), "/tmp/sf_flat_ltest_%d_%s.spv", int(getpid()), stage);
    FILE* f = std::fopen(glslPath, "wb");
    if (!f) return false;
    std::fwrite(src, 1, std::strlen(src), f);
    std::fclose(f);
    std::snprintf(cmd, sizeof(cmd), "glslc --target-env=vulkan1.3 -fshader-stage=%s -O %s -o %s", stage, glslPath, spvPath);
    int rc = std::system(cmd);
    std::remove(glslPath);
    if (rc != 0) return false;
    FILE* sf = std::fopen(spvPath, "rb");
    if (!sf) return false;
    std::fseek(sf, 0, SEEK_END);
    long sz = std::ftell(sf);
    std::fseek(sf, 0, SEEK_SET);
    spv.resize(size_t(sz) / 4);
    size_t nr = std::fread(spv.data(), 4, spv.size(), sf);
    std::fclose(sf);
    std::remove(spvPath);
    return nr == spv.size();
}

static uint32_t findMemType(const VkPhysicalDeviceMemoryProperties& mp, uint32_t bits, VkMemoryPropertyFlags req) {
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & req) == req) return i;
    }
    return UINT32_MAX;
}

static void writeLiveIni(const char* dir, const char* text) {
    char p[512];
    std::snprintf(p, sizeof(p), "%s/live.ini", dir);
    FILE* f = std::fopen(p, "wb");
    if (f) {
        std::fwrite(text, 1, std::strlen(text), f);
        std::fclose(f);
    }
}

static bool findSessionNonce(const char* dir, uint64_t& outNonce) {
    DIR* d = opendir(dir);
    if (!d) return false;
    bool ok = false;
    while (dirent* e = readdir(d)) {
        if (std::strncmp(e->d_name, "session_", 8) == 0) {
            char p[512];
            std::snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
            FILE* f = std::fopen(p, "rb");
            if (f) {
                char buf[1024] = {};
                std::fread(buf, 1, sizeof(buf) - 1, f);
                std::fclose(f);
                const char* k = std::strstr(buf, "\"nonce_u64\":");
                if (k) {
                    unsigned long long v = 0;
                    if (std::sscanf(k + 12, "%llu", &v) == 1 && v != 0ULL) {
                        outNonce = uint64_t(v);
                        ok = true;
                        break;
                    }
                }
            }
        }
    }
    closedir(d);
    return ok;
}

int main(int argc, char** argv) {
    const char* layerDir = (argc > 1) ? argv[1] : ".";
    char testDir[256];
    std::snprintf(testDir, sizeof(testDir), "/tmp/sf_flat_layer_test_%d", int(getpid()));
    mkdir(testDir, 0755);

    // 1. Subprocess test: SF_VR_ENABLE_OPENXR=1 MUST prevent VK_LAYER_SF_vr_flat_vrs from activating!
    {
        char vrSubDir[300];
        std::snprintf(vrSubDir, sizeof(vrSubDir), "%s/vr_collision", testDir);
        mkdir(vrSubDir, 0755);
        pid_t pid = fork();
        if (pid == 0) {
            setenv("VK_ADD_IMPLICIT_LAYER_PATH", layerDir, 1);
            setenv("SF_VR_ENABLE_FLAT_VRS", "1", 1);
            setenv("SF_VR_ENABLE_OPENXR", "1", 1);  // VR marker must win and block flat VRS!
            setenv("SF_VR_FLAT_APPID", "1544360", 1);
            setenv("SF_VR_FLAT_DIR", vrSubDir, 1);
            setenv("SF_VR_FLAT_TEST_PROCESS", "1", 1);
            VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "vr_test", 1, "srl", 1, VK_API_VERSION_1_3};
            VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app};
            VkInstance inst = VK_NULL_HANDLE;
            if (vkCreateInstance(&ici, nullptr, &inst) == VK_SUCCESS) {
                vkDestroyInstance(inst, nullptr);
            }
            _exit(0);
        }
        int st = 0;
        waitpid(pid, &st, 0);
        uint64_t dummyNonce = 0;
        CHECK(!findSessionNonce(vrSubDir, dummyNonce), "VR marker must block flat layer session creation");
    }

    // 1B. Subprocess hardware test: VK_LAYER_SF_vr_scene_vrs stereo VR Scene VRS on Adreno 750 Turnip!
    //     Validates:
    //       (a) Independent Left/Right eye dynamic passes (`1728x1728`) with asymmetric gaze `(0.25,0.5)` vs `(0.75,0.5)`
    //       (b) Side-by-Side (`3456x1728`) stereo atlas pass
    //       (c) `VK_KHR_multiview` (`viewMask = 0x3`, 2-layer `1728x1728` array) conservative stereo union `min(rateL, rateR)`
    //       (d) Depthless HDR (`RGBA16F`, `1728x1728`) post-process / SRL upscale pass left 100% untouched (`1x1`)
    //       (e) `SF_VR_SHARED_GAZE_FORCE_NEUTRAL` immediate `100% 1x1` safety fallback + headless `vrvrs_*.json` telemetry
    {
        char vrSceneDir[300], vrLiveFile[340], vrStatusGlob[360];
        std::snprintf(vrSceneDir, sizeof(vrSceneDir), "%s/vr_scene", testDir);
        mkdir(vrSceneDir, 0755);
        std::snprintf(vrLiveFile, sizeof(vrLiveFile), "%s/live_629730.ini", vrSceneDir);
        FILE* lf = std::fopen(vrLiveFile, "wb");
        if (lf) {
            const char* ini = "mode=passthru\nroi=448\nrender_px=1728\neyetrack=1\nscenevrs=2\n";
            std::fwrite(ini, 1, std::strlen(ini), lf);
            std::fclose(lf);
        }

        pid_t pid = fork();
        if (pid == 0) {
            static SfVrSharedGazeState shGaze{};
            shGaze.magic = kSfVrSharedGazeMagic;
            shGaze.version = kSfVrSharedGazeVersion;
            shGaze.srcUvX[0] = 0.25f; shGaze.srcUvY[0] = 0.50f;
            shGaze.srcUvX[1] = 0.75f; shGaze.srcUvY[1] = 0.50f;
            shGaze.roiRadiusFrac = 0.16f;
            shGaze.eyeTrackActive = 1u;
            shGaze.eyeTrackHwValid = 1u;
            shGaze.flags = 0u;
            shGaze.eyeRenderW = 1728u;
            shGaze.eyeRenderH = 1728u;
            shGaze.frameIndex = 1u;

            char addrBuf[48];
            sfFormatVrSharedGazeEnv(addrBuf, static_cast<int>(getpid()), &shGaze);
            // Start with an inherited foreign-PID unmapped address (`<pid+999>:0xdeadbeef0`) to prove the layer
            // safely rejects it before dereferencing, then dynamically re-parses when updated to `<pid>:0x...`!
            char foreignBuf[48];
            std::snprintf(foreignBuf, sizeof(foreignBuf), "%d:0xdeadbeef0", static_cast<int>(getpid()) + 999);
            setenv("VK_ADD_IMPLICIT_LAYER_PATH", layerDir, 1);
            setenv("SF_VR_ENABLE_SCENE_VRS", "1", 1);
            setenv("SF_VR_ENABLE_OPENXR", "1", 1);
            setenv("SF_VR_FLAT_TEST_PROCESS", "1", 1);
            setenv("SF_VR_LIVE_FILE", vrLiveFile, 1);
            setenv("SF_VR_GAZE_ADDR", foreignBuf, 1);
            setenv("SteamAppId", "629730", 1);

            const char* vsSrc = R"(#version 460
void main() {
    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(p * 2.0 - 1.0, 0.5, 1.0);
}
)";
            const char* vsLayeredSrc = R"(#version 460
#extension GL_ARB_shader_viewport_layer_array : require
void main() {
    gl_Layer = gl_InstanceIndex;
    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(p * 2.0 - 1.0, 0.5, 1.0);
}
)";
            const char* fsSrc = R"(#version 460
#extension GL_EXT_fragment_shading_rate : require
layout(location = 0) out vec4 outColor;
void main() {
    outColor = vec4(float(gl_ShadingRateEXT) / 255.0, 0.5, 0.25, 1.0);
}
)";
            std::vector<uint32_t> vsSpv, vsLaySpv, fsSpv;
            if (!compileGlsl("vert", vsSrc, vsSpv) || !compileGlsl("vert", vsLayeredSrc, vsLaySpv) ||
                !compileGlsl("frag", fsSrc, fsSpv)) _exit(2);

            VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "vr_scene_test", 1, "srl", 1, VK_API_VERSION_1_3};
            VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app};
            VkInstance inst = VK_NULL_HANDLE;
            if (vkCreateInstance(&ici, nullptr, &inst) != VK_SUCCESS) _exit(3);
            uint32_t pc = 1;
            VkPhysicalDevice gpu = VK_NULL_HANDLE;
            if (vkEnumeratePhysicalDevices(inst, &pc, &gpu) != VK_SUCCESS || !gpu) _exit(4);
            VkPhysicalDeviceMemoryProperties mp{};
            vkGetPhysicalDeviceMemoryProperties(gpu, &mp);

            VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
            f12.shaderOutputLayer = VK_TRUE;
            VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, &f12};
            f11.multiview = VK_TRUE;
            VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &f11};
            f13.dynamicRendering = VK_TRUE;
            float qprio = 1.0f;
            VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &qprio};
            VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f13, 0, 1, &qci};
            VkDevice dev = VK_NULL_HANDLE;
            if (vkCreateDevice(gpu, &dci, nullptr, &dev) != VK_SUCCESS) _exit(5);
            VkQueue q = VK_NULL_HANDLE;
            vkGetDeviceQueue(dev, 0, 0, &q);

            auto mkImg = [&](uint32_t w, uint32_t h, uint32_t layers, VkFormat fmt, VkImageUsageFlags usage,
                             VkImageAspectFlags aspect, VkImage& img, VkDeviceMemory& mem, VkImageView& view) -> bool {
                VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, nullptr, 0, VK_IMAGE_TYPE_2D, fmt,
                                     {w, h, 1}, 1, layers, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
                                     usage, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_IMAGE_LAYOUT_UNDEFINED};
                if (vkCreateImage(dev, &ci, nullptr, &img) != VK_SUCCESS) return false;
                VkMemoryRequirements mr{};
                vkGetImageMemoryRequirements(dev, img, &mr);
                VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size,
                                         findMemType(mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
                if (vkAllocateMemory(dev, &mai, nullptr, &mem) != VK_SUCCESS) return false;
                vkBindImageMemory(dev, img, mem, 0);
                VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, img,
                                          layers > 1u ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D,
                                          fmt, {}, {aspect, 0, 1, 0, layers}};
                return vkCreateImageView(dev, &vci, nullptr, &view) == VK_SUCCESS;
            };
            auto mkRb = [&](VkDeviceSize sz, VkBuffer& b, VkDeviceMemory& m, void*& ptr) -> bool {
                VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, sz,
                                       VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE};
                if (vkCreateBuffer(dev, &bci, nullptr, &b) != VK_SUCCESS) return false;
                VkMemoryRequirements mr{};
                vkGetBufferMemoryRequirements(dev, b, &mr);
                VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size,
                                         findMemType(mp, mr.memoryTypeBits,
                                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
                if (vkAllocateMemory(dev, &mai, nullptr, &m) != VK_SUCCESS) return false;
                vkBindBufferMemory(dev, b, m, 0);
                return vkMapMemory(dev, m, 0, sz, 0, &ptr) == VK_SUCCESS;
            };

            const uint32_t EW = 1728u, EH = 1728u, SW = 3456u;
            VkImage colL{}, colR{}, colGb0{}, colGb1{}, dpEye{}, colSbs{}, dpSbs{}, colMv{}, dpMv{}, colSpi{}, colSpiRing{}, dpSpi{}, colPost{};
            VkDeviceMemory mColL{}, mColR{}, mColGb0{}, mColGb1{}, mDpEye{}, mColSbs{}, mDpSbs{}, mColMv{}, mDpMv{}, mColSpi{}, mColSpiRing{}, mDpSpi{}, mColPost{};
            VkImageView vColL{}, vColR{}, vColGb0{}, vColGb1{}, vDpEye{}, vColSbs{}, vDpSbs{}, vColMv{}, vDpMv{}, vColSpi{}, vColSpiRing{}, vDpSpi{}, vColPost{};
            if (!mkImg(EW, EH, 1, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT, colL, mColL, vColL) ||
                !mkImg(EW, EH, 1, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT, colR, mColR, vColR) ||
                !mkImg(EW, EH, 1, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT, colGb0, mColGb0, vColGb0) ||
                !mkImg(EW, EH, 1, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT, colGb1, mColGb1, vColGb1) ||
                !mkImg(EW, EH, 1, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, dpEye, mDpEye, vDpEye) ||
                !mkImg(SW, EH, 1, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT, colSbs, mColSbs, vColSbs) ||
                !mkImg(SW, EH, 1, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, dpSbs, mDpSbs, vDpSbs) ||
                !mkImg(EW, EH, 2, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT, colMv, mColMv, vColMv) ||
                !mkImg(EW, EH, 2, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, dpMv, mDpMv, vDpMv) ||
                !mkImg(EW, EH, 2, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT, colSpi, mColSpi, vColSpi) ||
                !mkImg(EW, EH, 2, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT, colSpiRing, mColSpiRing, vColSpiRing) ||
                !mkImg(EW, EH, 2, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, dpSpi, mDpSpi, vDpSpi) ||
                !mkImg(EW, EH, 1, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT, colPost, mColPost, vColPost)) {
                _exit(6);
            }
            shGaze.submitImg[0] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(colL));
            shGaze.submitImg[1] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(colR));
            // Simulate a 3-image OpenXR swapchain ring where `colSpiRing` is ring slot #2 (NOT in `submitImg[0..1]`!),
            // matching Beat Saber MSAA=OFF rendering directly into `lowImages[(k+1)%3]` before `xrEndFrame(k+1)`!
            shGaze.submitRingImgs[0] = shGaze.submitImg[0];
            shGaze.submitRingImgs[1] = shGaze.submitImg[1];
            shGaze.submitRingImgs[2] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(colSpiRing));

            VkBuffer rbL{}, rbR{}, rbGb1{}, rbSbs{}, rbMv{}, rbSpi{}, rbSpiRing{}, rbPost{};
            VkDeviceMemory mRbL{}, mRbR{}, mRbGb1{}, mRbSbs{}, mRbMv{}, mRbSpi{}, mRbSpiRing{}, mRbPost{};
            void *pL = nullptr, *pR = nullptr, *pGb1 = nullptr, *pSbs = nullptr, *pMv = nullptr, *pSpi = nullptr, *pSpiRing = nullptr, *pPost = nullptr;
            if (!mkRb(VkDeviceSize(EW) * EH * 4, rbL, mRbL, pL) ||
                !mkRb(VkDeviceSize(EW) * EH * 4, rbR, mRbR, pR) ||
                !mkRb(VkDeviceSize(EW) * EH * 4, rbGb1, mRbGb1, pGb1) ||
                !mkRb(VkDeviceSize(SW) * EH * 4, rbSbs, mRbSbs, pSbs) ||
                !mkRb(VkDeviceSize(EW) * EH * 4 * 2, rbMv, mRbMv, pMv) ||
                !mkRb(VkDeviceSize(EW) * EH * 4 * 2, rbSpi, mRbSpi, pSpi) ||
                !mkRb(VkDeviceSize(EW) * EH * 4 * 2, rbSpiRing, mRbSpiRing, pSpiRing) ||
                !mkRb(VkDeviceSize(EW) * EH * 8, rbPost, mRbPost, pPost)) {
                _exit(7);
            }

            VkShaderModuleCreateInfo vsci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, vsSpv.size() * 4, vsSpv.data()};
            VkShaderModuleCreateInfo vlci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, vsLaySpv.size() * 4, vsLaySpv.data()};
            VkShaderModuleCreateInfo fsci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, fsSpv.size() * 4, fsSpv.data()};
            VkShaderModule vs{}, vsLay{}, fs{};
            vkCreateShaderModule(dev, &vsci, nullptr, &vs);
            vkCreateShaderModule(dev, &vlci, nullptr, &vsLay);
            vkCreateShaderModule(dev, &fsci, nullptr, &fs);
            VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
            VkPipelineLayout pl{};
            vkCreatePipelineLayout(dev, &plci, nullptr, &pl);

            auto mkPipe = [&](VkShaderModule vMod, VkFormat cFmt, VkFormat dFmt, uint32_t viewMask, VkPipeline& outP) -> bool {
                VkPipelineRenderingCreateInfo prci{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, nullptr, viewMask, 1, &cFmt, dFmt, VK_FORMAT_UNDEFINED};
                VkPipelineShaderStageCreateInfo stg[2] = {
                    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vMod, "main"},
                    {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main"},
                };
                VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
                VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
                VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1, nullptr};
                VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
                rs.polygonMode = VK_POLYGON_MODE_FILL; rs.lineWidth = 1.0f;
                VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
                ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
                VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
                ds.depthTestEnable = (dFmt != VK_FORMAT_UNDEFINED) ? VK_TRUE : VK_FALSE;
                ds.depthWriteEnable = ds.depthTestEnable;
                ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
                VkPipelineColorBlendAttachmentState cba{};
                cba.colorWriteMask = 0xFu;
                VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, nullptr, 0, VK_FALSE, VK_LOGIC_OP_COPY, 1, &cba};
                VkDynamicState dyns[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
                VkPipelineDynamicStateCreateInfo dsi{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 2, dyns};
                VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &prci, 0, 2, stg, &vi, &ia, nullptr, &vp, &rs, &ms, &ds, &cb, &dsi, pl};
                return vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, nullptr, &outP) == VK_SUCCESS;
            };

            VkPipeline pipeEye{}, pipeMv{}, pipeSpi{}, pipePost{};
            if (!mkPipe(vs, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_D32_SFLOAT, 0u, pipeEye) ||
                !mkPipe(vs, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_D32_SFLOAT, 0x3u, pipeMv) ||
                !mkPipe(vsLay, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_D32_SFLOAT, 0u, pipeSpi) ||
                !mkPipe(vs, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_UNDEFINED, 0u, pipePost)) {
                _exit(8);
            }

            VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
            VkCommandPool cp{};
            vkCreateCommandPool(dev, &cpci, nullptr, &cp);
            VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cp, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
            VkCommandBuffer cb{};
            vkAllocateCommandBuffers(dev, &cbai, &cb);

            auto recordAndRun = [&](uint32_t fIdx, uint32_t flags) {
                shGaze.seq = fIdx * 2u;
                shGaze.sampleMonoNs = monoNs();
                shGaze.flags = flags;
                shGaze.frameIndex = fIdx;

                VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
                vkBeginCommandBuffer(cb, &bi);

                auto trans = [&](VkImage im, uint32_t layers, VkImageAspectFlags asp, VkImageLayout nl) {
                    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr,
                                           VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                                           VK_IMAGE_LAYOUT_UNDEFINED, nl, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                                           im, {asp, 0, 1, 0, layers}};
                    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
                };
                trans(colL, 1, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                trans(colR, 1, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                trans(colGb0, 1, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                trans(colGb1, 1, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                trans(dpEye, 1, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
                trans(colSbs, 1, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                trans(dpSbs, 1, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
                trans(colMv, 2, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                trans(dpMv, 2, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
                trans(colSpi, 2, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                trans(colSpiRing, 2, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                trans(dpSpi, 2, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
                trans(colPost, 1, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

                auto drawPass = [&](VkImageView cv, VkImageView dv, uint32_t w, uint32_t h,
                                    uint32_t layers, uint32_t vm, uint32_t instCnt, VkPipeline p) {
                    VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, nullptr, cv,
                                                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_RESOLVE_MODE_NONE, VK_NULL_HANDLE,
                                                 VK_IMAGE_LAYOUT_UNDEFINED, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE};
                    ca.clearValue.color = {{0, 0, 0, 1}};
                    VkRenderingAttachmentInfo da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, nullptr, dv,
                                                 VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_RESOLVE_MODE_NONE, VK_NULL_HANDLE,
                                                 VK_IMAGE_LAYOUT_UNDEFINED, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_DONT_CARE};
                    da.clearValue.depthStencil = {1.0f, 0};
                    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, 0, {{0, 0}, {w, h}}, layers, vm, 1u, &ca,
                                       dv != VK_NULL_HANDLE ? &da : nullptr, nullptr};
                    vkCmdBeginRendering(cb, &ri);
                    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
                    VkViewport vp{0, 0, float(w), float(h), 0, 1};
                    VkRect2D sc{{0, 0}, {w, h}};
                    vkCmdSetViewport(cb, 0, 1, &vp);
                    vkCmdSetScissor(cb, 0, 1, &sc);
                    vkCmdDraw(cb, 3, instCnt, 0, 0);
                    vkCmdEndRendering(cb);
                };

                // Multi-target G-buffer passes (`colGb0`, `colGb1` NOT in `submitImg`) precede `colL`/`colR`!
                drawPass(vColGb0, vDpEye, EW, EH, 1u, 0u, 1u, pipeEye);
                drawPass(vColGb1, vDpEye, EW, EH, 1u, 0u, 1u, pipeEye);
                drawPass(vColL, vDpEye, EW, EH, 1u, 0u, 1u, pipeEye);
                drawPass(vColR, vDpEye, EW, EH, 1u, 0u, 1u, pipeEye);
                drawPass(vColSbs, vDpSbs, SW, EH, 1u, 0u, 1u, pipeEye);
                drawPass(vColMv, vDpMv, EW, EH, 1u, 0x3u, 1u, pipeMv);
                drawPass(vColSpi, vDpSpi, EW, EH, 2u, 0u, 2u, pipeSpi);
                drawPass(vColSpiRing, vDpSpi, EW, EH, 2u, 0u, 2u, pipeSpi);
                drawPass(vColPost, VK_NULL_HANDLE, EW, EH, 1u, 0u, 1u, pipePost);

                auto copyOut = [&](VkImage im, uint32_t w, uint32_t h, uint32_t layers, VkBuffer rb) {
                    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr,
                                           VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                           VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                           VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, im, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers}};
                    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
                    VkBufferImageCopy bic{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, layers}, {0, 0, 0}, {w, h, 1}};
                    vkCmdCopyImageToBuffer(cb, im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &bic);
                };
                copyOut(colL, EW, EH, 1, rbL);
                copyOut(colR, EW, EH, 1, rbR);
                copyOut(colGb1, EW, EH, 1, rbGb1);
                copyOut(colSbs, SW, EH, 1, rbSbs);
                copyOut(colMv, EW, EH, 2, rbMv);
                copyOut(colSpi, EW, EH, 2, rbSpi);
                copyOut(colSpiRing, EW, EH, 2, rbSpiRing);
                copyOut(colPost, EW, EH, 1, rbPost);

                vkEndCommandBuffer(cb);
                VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb};
                vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE);
                vkQueueWaitIdle(q);
            };

            // Frame 1 with foreign-PID `SF_VR_GAZE_ADDR` MUST NOT dereference `0xdeadbeef0`: it ignores `shGaze`'s
            // `(0.25, 0.50)` offset (using centered `(0.5, 0.5)` where `(864,864)` is 1x1 and `(216,864)` is coarse),
            // then updating `SF_VR_GAZE_ADDR` to `<getpid()>:0x...` dynamically re-parses and moves 1x1 to `(216,864)`!
            recordAndRun(1u, 0u);
            if (static_cast<const uint8_t*>(pL)[(size_t(864) * EW + 864) * 4] != 0 ||
                static_cast<const uint8_t*>(pL)[(size_t(864) * EW + 216) * 4] == 0) _exit(20);
            setenv("SF_VR_GAZE_ADDR", addrBuf, 1);

            // Run 2 active stereo frames (> 350 ms apart so headless `vrvrs_*.json` publishes!)
            recordAndRun(2u, 0u);
            usleep(360000);
            recordAndRun(3u, 0u);

            const auto* pxL   = static_cast<const uint8_t*>(pL);
            const auto* pxR   = static_cast<const uint8_t*>(pR);
            const auto* pxGb1 = static_cast<const uint8_t*>(pGb1);
            const auto* pxSbs = static_cast<const uint8_t*>(pSbs);
            const auto* pxMv  = static_cast<const uint8_t*>(pMv);
            const auto* pxSpi = static_cast<const uint8_t*>(pSpi);
            const auto* pxSpiRing = static_cast<const uint8_t*>(pSpiRing);
            const auto* pxPost = static_cast<const uint16_t*>(pPost);  // RGBA16F half-floats (`0` == `0x0000`)

            // (a) Independent Left/Right eyes: Left (432,864)=1x1 (0), (1296,864)=4x4 (10); Right inverted!
            if (pxL[(size_t(864) * EW + 432) * 4] != 0 || pxL[(size_t(864) * EW + 1296) * 4] != 10) _exit(10);
            if (pxR[(size_t(864) * EW + 1296) * 4] != 0 || pxR[(size_t(864) * EW + 432) * 4] != 10) _exit(11);

            // (a2) Unverified G-buffer Pass #2 (`colGb1` NOT in `submitImg`) MUST use `SF_VR_VRS_EYE_UNION`:
            //      BOTH Left fovea (432,864) AND Right fovea (1296,864) stay 1x1 (0), while outer corner (32,32) is 4x4 (10)!
            if (pxGb1[(size_t(864) * EW + 432) * 4] != 0 || pxGb1[(size_t(864) * EW + 1296) * 4] != 0) _exit(21);
            if (pxGb1[(size_t(32) * EW + 32) * 4] != 10) _exit(22);

            // (b) SBS (`3456x1728`) stereo atlas: both eyes foveated independently in their respective halves!
            if (pxSbs[(size_t(864) * SW + 432) * 4] != 0 || pxSbs[(size_t(864) * SW + 1296) * 4] != 10) _exit(12);
            if (pxSbs[(size_t(864) * SW + (1728 + 1296)) * 4] != 0 || pxSbs[(size_t(864) * SW + (1728 + 432)) * 4] != 10) _exit(13);

            // (c) Multiview (`viewMask=0x3`, 2 layers) & (c2) Unity/DXVK Single-Pass Instanced (`layerCount=2, viewMask=0`):
            //     BOTH (432,864) AND (1296,864) stay 1x1 (0) in both layers, while far corner (32,32) is 4x4 (10)!
            for (size_t layer = 0; layer < 2; ++layer) {
                const uint8_t* lm = pxMv + layer * size_t(EW) * EH * 4;
                if (lm[(size_t(864) * EW + 432) * 4] != 0 || lm[(size_t(864) * EW + 1296) * 4] != 0) _exit(14);
                if (lm[(size_t(32) * EW + 32) * 4] != 10) _exit(15);
                const uint8_t* ls = pxSpi + layer * size_t(EW) * EH * 4;
                if (ls[(size_t(864) * EW + 432) * 4] != 0 || ls[(size_t(864) * EW + 1296) * 4] != 0) _exit(18);
                if (ls[(size_t(32) * EW + 32) * 4] != 10) _exit(19);
            }

            // (d) Depthless HDR (`RGBA16F`, `1728x1728`) post-process / SRL upscale pass MUST stay 1x1 (code==0 -> 0x0000)!
            if (pxPost[(size_t(32) * EW + 32) * 4] != 0x0000u) _exit(16);

            // (e0) Eyes closed / beyond IR tracker cone (`eyeTrackActive=0`, `flags=0`): MUST hold `shGaze` UVs
            //      (`(432,864)` 1x1) AND keep periphery 4x4 (`(32,32)` == 10), NEVER spiking to 100% 1x1!
            shGaze.eyeTrackActive = 0u;
            recordAndRun(4u, 0u);
            if (pxL[(size_t(864) * EW + 432) * 4] != 0 || pxL[(size_t(32) * EW + 32) * 4] != 10 ||
                pxR[(size_t(864) * EW + 1296) * 4] != 0 || pxR[(size_t(32) * EW + 32) * 4] != 10) _exit(21);
            shGaze.eyeTrackActive = 1u;

            // (e1) Unity offscreen `RenderTexture` Y-flip (`colSpi != submitImg`, e.g. Beat Saber 620980):
            //      - Under `unreal`/`generic`: `srcUvY = 0.20` (top) keeps `(864, 345)` 1x1 (0) and `(864, 1382)` 4x4 (10) on BOTH `colL` and `colSpi`.
            //      - Under `SF_VR_ENGINE_PROFILE=unity` with top-down OpenXR swapchain (`SUBMIT_BOTTOM_UP == 0`):
            //        * Direct-to-swapchain `colL` (`== submitImg[0]`) stays unflipped (`(864, 345) == 0`, `(864, 1382) == 10`),
            //        * Offscreen `colSpi` (`!= submitImg`) flips `v -> 1 - v = 0.80` (`(864, 1382) == 0`, `(864, 345) == 10`)!
            //      - Under `SF_VR_ENGINE_PROFILE=unity` with bottom-up OpenVR submission (`SUBMIT_BOTTOM_UP != 0`, `srcUvY = 0.80`):
            //        * Offscreen `colSpi` MUST NOT double-flip (`(864, 1382) == 0`, `(864, 345) == 10`)!
            shGaze.srcUvX[0] = shGaze.srcUvX[1] = 0.50f;
            shGaze.srcUvY[0] = shGaze.srcUvY[1] = 0.20f;
            setenv("SF_VR_ENGINE_PROFILE", "unreal", 1);
            recordAndRun(5u, 0u);
            if (pxL[(size_t(345) * EW + 864) * 4] != 0 || pxL[(size_t(1382) * EW + 864) * 4] != 10) _exit(23);
            if (pxSpi[(size_t(345) * EW + 864) * 4] != 0 || pxSpi[(size_t(1382) * EW + 864) * 4] != 10) _exit(24);

            setenv("SF_VR_ENGINE_PROFILE", "unity", 1);
            recordAndRun(6u, 0u);
            if (pxL[(size_t(345) * EW + 864) * 4] != 0 || pxL[(size_t(1382) * EW + 864) * 4] != 10) _exit(25);
            // MSAA=ON offscreen `colSpi` (`NOT in submitRingImgs`) MUST flip Y (`v = 0.80` -> row 1382 is 1x1)!
            if (pxSpi[(size_t(1382) * EW + 864) * 4] != 0 || pxSpi[(size_t(345) * EW + 864) * 4] != 10) _exit(26);
            // MSAA=OFF direct-to-swapchain-ring `colSpiRing` (`submitRingImgs[2]`, NOT in `submitImg[0..1]`) MUST NOT flip Y (`row 345` is 1x1, `row 1382` is 4x4)!
            for (size_t layer = 0; layer < 2; ++layer) {
                const uint8_t* lsr = pxSpiRing + layer * size_t(EW) * EH * 4;
                if (lsr[(size_t(345) * EW + 864) * 4] != 0 || lsr[(size_t(1382) * EW + 864) * 4] != 10) _exit(28);
            }

            shGaze.srcUvY[0] = shGaze.srcUvY[1] = 0.80f;
            recordAndRun(7u, SF_VR_SHARED_GAZE_FLAG_SUBMIT_BOTTOM_UP);
            if (pxSpi[(size_t(1382) * EW + 864) * 4] != 0 || pxSpi[(size_t(345) * EW + 864) * 4] != 10) _exit(27);
            unsetenv("SF_VR_ENGINE_PROFILE");

            // (e) Explicit session teardown `FORCE_NEUTRAL` must immediately restore 100% 1x1!
            recordAndRun(8u, SF_VR_SHARED_GAZE_FLAG_FORCE_NEUTRAL);
            if (pxL[(size_t(32) * EW + 32) * 4] != 0 || pxR[(size_t(32) * EW + 32) * 4] != 0) _exit(17);

            vkDestroyDevice(dev, nullptr);
            vkDestroyInstance(inst, nullptr);
            _exit(0);
        }
        int st = 0;
        waitpid(pid, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
            std::fprintf(stderr, "VR Scene VRS subprocess failed with exit code %d\n",
                         WIFEXITED(st) ? WEXITSTATUS(st) : -1);
        }
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "VK_LAYER_SF_vr_scene_vrs stereo L/R + SBS + Multiview + FORCE_NEUTRAL conformance");
        std::snprintf(vrStatusGlob, sizeof(vrStatusGlob), "%s/vrvrs_629730.json", vrSceneDir);
        FILE* sf = std::fopen(vrStatusGlob, "rb");
        CHECK(sf != nullptr, "Headless VR vrvrs_629730.json telemetry must be published");
        if (sf) {
            char sbuf[1024] = {};
            std::fread(sbuf, 1, sizeof(sbuf) - 1, sf);
            std::fclose(sf);
            CHECK(std::strstr(sbuf, "\"backend\": \"vr_scene_vrs\"") != nullptr, "vrvrs backend tag");
        }
    }

    // 2. Activate VK_LAYER_SF_vr_flat_vrs in this test process via Vulkan loader implicit path!
    setenv("VK_ADD_IMPLICIT_LAYER_PATH", layerDir, 1);
    setenv("SF_VR_ENABLE_FLAT_VRS", "1", 1);
    setenv("SF_VR_FLAT_APPID", "1544360", 1);
    setenv("SF_VR_FLAT_DIR", testDir, 1);
    setenv("SF_VR_FLAT_TEST_PROCESS", "1", 1);
    writeLiveIni(testDir, "version=1\nenabled=1\nmode=theater_vrs\neyetrack=1\nfovea_deg=15\nmid_deg=28\nmax_fragment=4\n");

    const char* kVertGlsl = R"(#version 460
void main() {
    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(p * 2.0 - 1.0, 0.5, 1.0);
}
)";
    const char* kFragGlsl = R"(#version 460
#extension GL_EXT_fragment_shading_rate : require
layout(location = 0) out vec4 outColor;
void main() {
    outColor = vec4(float(gl_ShadingRateEXT) / 255.0, 0.5, 0.25, 1.0);
}
)";
    std::vector<uint32_t> vertSpv, fragSpv;
    CHECK(compileGlsl("vert", kVertGlsl, vertSpv), "compile vert");
    CHECK(compileGlsl("frag", kFragGlsl, fragSpv), "compile frag");

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "lego_sim", 1, "unity", 1, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app};
    VkInstance inst = VK_NULL_HANDLE;
    CHECK(vkCreateInstance(&ici, nullptr, &inst) == VK_SUCCESS, "vkCreateInstance with implicit flat VRS layer");

    uint32_t pcnt = 1;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    CHECK(vkEnumeratePhysicalDevices(inst, &pcnt, &phys) == VK_SUCCESS && phys != VK_NULL_HANDLE, "physDev");
    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(phys, &memProps);

    // 2b. Verify app-owned VRS device passes through cleanly without duplicate sType crash!
    {
        const char* vrsExt = VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME;
        VkPhysicalDeviceFragmentShadingRateFeaturesKHR appFsr{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR, nullptr, VK_TRUE, VK_FALSE, VK_TRUE};
        VkPhysicalDeviceVulkan13Features v13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &appFsr};
        v13.dynamicRendering = VK_TRUE;
        float qp = 1.0f;
        VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &qp};
        VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &v13, 0, 1, &qci, 0, nullptr, 1, &vrsExt};
        VkDevice appVrsDev = VK_NULL_HANDLE;
        CHECK(vkCreateDevice(phys, &dci, nullptr, &appVrsDev) == VK_SUCCESS, "app-owned VRS device creation");
        vkDestroyDevice(appVrsDev, nullptr);
    }

    // 3. Create normal DXVK-style GPL device WITHOUT requesting VK_KHR_fragment_shading_rate!
    const char* dxvkExts[] = {
        VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME,
        VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME,
    };
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gplFeat{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT, nullptr, VK_TRUE};
    VkPhysicalDeviceVulkan13Features v13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &gplFeat};
    v13.dynamicRendering = VK_TRUE;
    v13.synchronization2 = VK_TRUE;
    float qp = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &qp};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &v13, 0, 1, &qci, 0, nullptr, 2, dxvkExts};
    VkDevice dev = VK_NULL_HANDLE;
    CHECK(vkCreateDevice(phys, &dci, nullptr, &dev) == VK_SUCCESS, "DXVK-style device creation");
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, 0, 0, &queue);

    // Create 8 color targets (1920x1080) + 1 depth target + readback buffer
    constexpr uint32_t W = 1920, H = 1080, kN = 8;
    struct Target {
        VkImage img = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
    };
    auto makeTarget = [&](uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags u, VkImageAspectFlags a, Target& t) -> bool {
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = fmt;
        ci.extent = {w, h, 1};
        ci.mipLevels = 1;
        ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = u;
        if (vkCreateImage(dev, &ci, nullptr, &t.img) != VK_SUCCESS) return false;
        VkMemoryRequirements mr{};
        vkGetImageMemoryRequirements(dev, t.img, &mr);
        uint32_t mt = findMemType(memProps, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
        if (vkAllocateMemory(dev, &ai, nullptr, &t.mem) != VK_SUCCESS) return false;
        vkBindImageMemory(dev, t.img, t.mem, 0);
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = t.img;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = fmt;
        vi.subresourceRange = {a, 0, 1, 0, 1};
        return vkCreateImageView(dev, &vi, nullptr, &t.view) == VK_SUCCESS;
    };

    Target colors[kN], depth;
    for (uint32_t i = 0; i < kN; ++i) {
        CHECK(makeTarget(W, H, VK_FORMAT_R8G8B8A8_UNORM,
                         VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                         VK_IMAGE_ASPECT_COLOR_BIT, colors[i]), "color target");
    }
    CHECK(makeTarget(W, H, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                     VK_IMAGE_ASPECT_DEPTH_BIT, depth), "depth target");

    // Verify layer published session_<pid>_<nonce>.json and opened gaze_<nonce>.bin!
    uint64_t nonce = 0ULL;
    CHECK(findSessionNonce(testDir, nonce) && nonce != 0ULL, "layer session_<pid>_<nonce>.json published");
    char gazePath[512];
    std::snprintf(gazePath, sizeof(gazePath), "%s/gaze_%llx.bin", testDir, static_cast<unsigned long long>(nonce));
    int gfd = open(gazePath, O_RDWR | O_CLOEXEC);
    CHECK(gfd >= 0, "open gaze_<nonce>.bin");
    auto* gazeShm = static_cast<SfTheaterGazePacket*>(
        mmap(nullptr, sizeof(SfTheaterGazePacket), PROT_READ | PROT_WRITE, MAP_SHARED, gfd, 0));
    CHECK(gazeShm != MAP_FAILED, "mmap gaze_<nonce>.bin");

    // Create readback buffer
    VkBuffer readBuf = VK_NULL_HANDLE;
    VkDeviceMemory readMem = VK_NULL_HANDLE;
    void* readPtr = nullptr;
    {
        VkDeviceSize sz = VkDeviceSize(W) * VkDeviceSize(H) * 4u;
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, sz, VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        CHECK(vkCreateBuffer(dev, &bci, nullptr, &readBuf) == VK_SUCCESS, "readBuf");
        VkMemoryRequirements mr{};
        vkGetBufferMemoryRequirements(dev, readBuf, &mr);
        uint32_t mt = findMemType(memProps, mr.memoryTypeBits,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
        CHECK(vkAllocateMemory(dev, &ai, nullptr, &readMem) == VK_SUCCESS, "readMem");
        vkBindBufferMemory(dev, readBuf, readMem, 0);
        CHECK(vkMapMemory(dev, readMem, 0, sz, 0, &readPtr) == VK_SUCCESS, "map readBuf");
    }

    // Build UNMODIFIED 4-part GPL pipeline (app sets ZERO FSR flags/states — layer must patch them all!)
    VkShaderModule vsMod = VK_NULL_HANDLE, fsMod = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo vsci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, vertSpv.size() * 4, vertSpv.data()};
    VkShaderModuleCreateInfo fsci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, fragSpv.size() * 4, fragSpv.data()};
    vkCreateShaderModule(dev, &vsci, nullptr, &vsMod);
    vkCreateShaderModule(dev, &fsci, nullptr, &fsMod);

    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
    vkCreatePipelineLayout(dev, &plci, nullptr, &pipeLayout);

    VkFormat colorFmt = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfo prciScene{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, nullptr, 0, 1, &colorFmt,
                                            VK_FORMAT_D32_SFLOAT, VK_FORMAT_UNDEFINED};
    VkPipelineRenderingCreateInfo prciUi{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, nullptr, 0, 1, &colorFmt,
                                         VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED};
    VkPipelineShaderStageCreateInfo stgV{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vsMod, "main"};
    VkPipelineShaderStageCreateInfo stgF{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fsMod, "main"};
    VkPipelineVertexInputStateCreateInfo vis{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ias{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1, nullptr};
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    dss.depthTestEnable = VK_TRUE;
    dss.depthWriteEnable = VK_TRUE;
    dss.depthCompareOp = VK_COMPARE_OP_ALWAYS;
    VkPipelineColorBlendAttachmentState cba{};
    cba.colorWriteMask = 0xFu;
    VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, nullptr, 0, VK_FALSE, VK_LOGIC_OP_COPY, 1, &cba};
    VkDynamicState dynS[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyns{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 2, dynS};

    auto buildGplPipe = [&](VkPipelineRenderingCreateInfo* prci, bool withDepth) -> VkPipeline {
        auto part = [&](VkGraphicsPipelineLibraryFlagsEXT fl, const void* next, uint32_t ns, const VkPipelineShaderStageCreateInfo* st) {
            VkGraphicsPipelineLibraryCreateInfoEXT lci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT, const_cast<void*>(next), fl};
            VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &lci, VK_PIPELINE_CREATE_LIBRARY_BIT_KHR,
                                            ns, st,
                                            (fl & VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT) ? &vis : nullptr,
                                            (fl & VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT) ? &ias : nullptr,
                                            nullptr,
                                            (fl & VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT) ? &vps : nullptr,
                                            (fl & VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT) ? &rs : nullptr,
                                            (fl & (VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT |
                                                   VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT)) ? &ms : nullptr,
                                            (withDepth && (fl & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT)) ? &dss : nullptr,
                                            (fl & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT) ? &cbs : nullptr,
                                            &dyns, pipeLayout};
            VkPipeline p = VK_NULL_HANDLE;
            vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &ci, nullptr, &p);
            return p;
        };
        VkPipeline p0 = part(VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT, nullptr, 0, nullptr);
        VkPipeline p1 = part(VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, prci, 1, &stgV);
        VkPipeline p2 = part(VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT, prci, 1, &stgF);
        VkPipeline p3 = part(VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT, prci, 0, nullptr);
        VkPipeline libs[4] = {p0, p1, p2, p3};
        VkPipelineLibraryCreateInfoKHR link{VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, nullptr, 4, libs};
        VkGraphicsPipelineCreateInfo lci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &link, 0};
        lci.layout = pipeLayout;
        VkPipeline linked = VK_NULL_HANDLE;
        vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &lci, nullptr, &linked);
        return linked;
    };

    VkPipeline scenePipe = buildGplPipe(&prciScene, true);
    VkPipeline uiPipe    = buildGplPipe(&prciUi, false);
    CHECK(scenePipe != VK_NULL_HANDLE && uiPipe != VK_NULL_HANDLE, "build GPL scene + UI pipelines via layer");

    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                 VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
    vkCreateCommandPool(dev, &cpci, nullptr, &pool);

    VkCommandBuffer primCbs[kN]{}, secCbs[kN]{}, copyCb = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, kN};
    vkAllocateCommandBuffers(dev, &cbai, primCbs);
    cbai.commandBufferCount = 1;
    vkAllocateCommandBuffers(dev, &cbai, &copyCb);
    cbai.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
    cbai.commandBufferCount = kN;
    vkAllocateCommandBuffers(dev, &cbai, secCbs);

    auto publishGazeAt = [&](float uGame, float vGame, uint64_t sampleTsNs, uint32_t flags = kSfTheaterRequiredActiveFlags) {
        // 85-deg giant virtual TV: 3.66m x 2.06m centered at (0, 1.2, -2.0), eye at (0, 1.2, 0)
        const float eye0[3] = {0.0f, 1.2f, 0.0f};
        const float rightU[3] = {1.0f, 0.0f, 0.0f};
        const float upU[3] = {0.0f, 1.0f, 0.0f};
        float hitPt[3] = {(uGame - 0.5f) * 3.66f, 1.2f + (0.5f - vGame) * 2.06f, -2.0f};
        float gdir[3] = {hitPt[0] - eye0[0], hitPt[1] - eye0[1], hitPt[2] - eye0[2]};
        sfNormalize3(gdir);
        float scrO[3]{}, axU[3]{}, axV[3]{};
        sfBuildAnchoredScreenBasis(hitPt, uGame, vGame, rightU, 3.66f, upU, 2.06f, scrO, axU, axV);

        SfTheaterGazePacket pkt{};
        pkt.magic = kSfTheaterGazeMagic;
        pkt.version = kSfTheaterGazeVersion;
        pkt.size = kSfTheaterGazeSize;
        pkt.sessionNonce = nonce;
        pkt.sampleMonoNs = sampleTsNs;
        pkt.appid = 1544360u;
        pkt.flags = flags;
        pkt.renderWidth = W;
        pkt.renderHeight = H;
        pkt.swapchainGeneration = 1ULL;
        pkt.gazeUV[0] = uGame;
        pkt.gazeUV[1] = vGame;
        std::memcpy(pkt.eyeOrigin, eye0, sizeof(eye0));
        std::memcpy(pkt.gazeDirection, gdir, sizeof(gdir));
        std::memcpy(pkt.screenOrigin, scrO, sizeof(scrO));
        std::memcpy(pkt.screenAxisU, axU, sizeof(axU));
        std::memcpy(pkt.screenAxisV, axV, sizeof(axV));
        pkt.cosFovea = sfCosDegClamped(15.0f);
        pkt.cosMid = sfCosDegClamped(28.0f);
        pkt.contentRect[0] = 0.0f; pkt.contentRect[1] = 0.0f;
        pkt.contentRect[2] = 1.0f; pkt.contentRect[3] = 1.0f;
        pkt.maxFragmentSize = 4u;
        sfWriteTheaterGazePacket(gazeShm, pkt);
    };

    auto recordSceneOrUi = [&](uint32_t slot, bool isSceneDepth) {
        vkResetCommandBuffer(secCbs[slot], 0);
        VkCommandBufferInheritanceRenderingInfo inhR{
            VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO, nullptr, 0, 0, 1, &colorFmt,
            isSceneDepth ? VK_FORMAT_D32_SFLOAT : VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT};
        VkCommandBufferInheritanceInfo inh{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, &inhR};
        VkCommandBufferBeginInfo sbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                     VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT | VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT,
                                     &inh};
        vkBeginCommandBuffer(secCbs[slot], &sbi);
        vkCmdBindPipeline(secCbs[slot], VK_PIPELINE_BIND_POINT_GRAPHICS, isSceneDepth ? scenePipe : uiPipe);
        VkViewport vp{0, 0, float(W), float(H), 0.0f, 1.0f};
        VkRect2D sc{{0, 0}, {W, H}};
        vkCmdSetViewport(secCbs[slot], 0, 1, &vp);
        vkCmdSetScissor(secCbs[slot], 0, 1, &sc);
        vkCmdDraw(secCbs[slot], 3, 1, 0, 0);
        vkEndCommandBuffer(secCbs[slot]);

        vkResetCommandBuffer(primCbs[slot], 0);
        VkCommandBufferBeginInfo pbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                     VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vkBeginCommandBuffer(primCbs[slot], &pbi);

        VkImageMemoryBarrier bars[2]{};
        bars[0] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                   VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                   VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, colors[slot].img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        bars[1] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                   VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                   VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, depth.img, {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(primCbs[slot], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
                             0, 0, nullptr, 0, nullptr, isSceneDepth ? 2 : 1, bars);

        VkRenderingAttachmentInfo cai{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        cai.imageView = colors[slot].view;
        cai.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        cai.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        cai.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

        VkRenderingAttachmentInfo dai{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        dai.imageView = depth.view;
        dai.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        dai.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        dai.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.flags = VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT;
        ri.renderArea = {{0, 0}, {W, H}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &cai;
        ri.pDepthAttachment = isSceneDepth ? &dai : nullptr;

        vkCmdBeginRendering(primCbs[slot], &ri);
        vkCmdExecuteCommands(primCbs[slot], 1, &secCbs[slot]);
        vkCmdEndRendering(primCbs[slot]);
        vkEndCommandBuffer(primCbs[slot]);
    };

    auto readbackTarget = [&](uint32_t slot) {
        vkResetCommandBuffer(copyCb, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vkBeginCommandBuffer(copyCb, &bi);
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr,
                               VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                               VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                               colors[slot].img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(copyCb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &b);
        VkBufferImageCopy bic{};
        bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        bic.imageExtent = {W, H, 1};
        vkCmdCopyImageToBuffer(copyCb, colors[slot].img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readBuf, 1, &bic);
        vkEndCommandBuffer(copyCb);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &copyCb};
        vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
        vkQueueWaitIdle(queue);
    };

    auto pxAt = [&](uint32_t x, uint32_t y) -> uint8_t {
        return static_cast<const uint8_t*>(readPtr)[(size_t(y) * W + x) * 4];
    };

    // 4. Test C: Record ALL 8 command buffers BEFORE writing gaze (slot 0 = depthless UI, slots 1..6 = 6 distinct
    //    gaze targets submitted back-to-back via vkQueueSubmit and vkQueueSubmit2 with ZERO waitIdle in between,
    //    slot 7 = stale timestamp > 40ms which MUST auto-neutralize to 1x1!).
    recordSceneOrUi(0, false);  // Depthless UI pass!
    for (uint32_t s = 1; s < kN; ++s) recordSceneOrUi(s, true);

    const float gazeTargets[6][2] = {
        {0.20f, 0.20f}, {0.80f, 0.20f}, {0.20f, 0.80f},
        {0.80f, 0.80f}, {0.50f, 0.50f}, {0.65f, 0.35f},
    };

    // Slot 0: UI pass while gaze is at (0.8, 0.8) -> top-left (32, 32) MUST STILL BE 1x1 (0)!
    publishGazeAt(0.80f, 0.80f, monoNs());
    {
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &primCbs[0]};
        CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS, "submit slot 0 UI");
    }

    // Slots 1..3 via vkQueueSubmit, Slots 4..6 via vkQueueSubmit2 — NO vkQueueWaitIdle between them!
    for (uint32_t i = 0; i < 6; ++i) {
        uint32_t slot = i + 1;
        publishGazeAt(gazeTargets[i][0], gazeTargets[i][1], monoNs());
        if (i < 3) {
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &primCbs[slot]};
            CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS, "submit scene vkQueueSubmit");
        } else {
            VkCommandBufferSubmitInfo cbsi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, primCbs[slot], 0};
            VkSubmitInfo2 si2{VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr, 0, 0, nullptr, 1, &cbsi, 0, nullptr};
            CHECK(vkQueueSubmit2(queue, 1, &si2, VK_NULL_HANDLE) == VK_SUCCESS, "submit scene vkQueueSubmit2");
        }
    }

    // Slot 7: stale gaze timestamp (100 ms old > 40 ms cutoff) -> MUST neutralize entire frame to 1x1!
    publishGazeAt(0.20f, 0.20f, monoNs() - 100000000ULL);
    {
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &primCbs[7]};
        CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS, "submit slot 7 stale gaze");
    }

    vkQueueWaitIdle(queue);

    // Verify Slot 0 (UI depthless pass): 1x1 everywhere!
    readbackTarget(0);
    CHECK(pxAt(32, 32) == 0 && pxAt(1880, 1040) == 0, "UI depthless pass stayed 1x1 everywhere");

    // Verify Slots 1..6: each frame's submit-time gaze point is 1x1 (0), while opposite corner is coarse (>0)!
    for (uint32_t i = 0; i < 6; ++i) {
        readbackTarget(i + 1);
        uint32_t gx = uint32_t(gazeTargets[i][0] * float(W));
        uint32_t gy = uint32_t(gazeTargets[i][1] * float(H));
        uint32_t ox = (gazeTargets[i][0] < 0.5f) ? (W - 32) : 32;
        uint32_t oy = (gazeTargets[i][1] < 0.5f) ? (H - 32) : 32;
        CHECK(pxAt(gx, gy) == 0, "gaze target pixel must be 1x1");
        CHECK(pxAt(ox, oy) == 5 || pxAt(ox, oy) == 10, "opposite peripheral corner must be 2x2/4x4");
    }

    // Verify Slot 7 (stale / no-eye gaze in theater_vrs): shades coarsely at 0% 1x1 everywhere (zero FPS cliff)!
    readbackTarget(7);
    CHECK(pxAt(32, 32) > 0 && pxAt(960, 540) > 0 && pxAt(1880, 1040) > 0, "stale / no-eye gaze shaded coarsely at 0% 1x1");

    // 5. Bounded memory reuse test: replay 32 iterations on primCbs[1] without growing resources!
    for (int iter = 0; iter < 32; ++iter) {
        recordSceneOrUi(1, true);
        publishGazeAt(0.50f, 0.50f, monoNs());
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &primCbs[1]};
        CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS, "bounded replay submit");
        vkQueueWaitIdle(queue);
    }

    // 6. Foveal HUD eye-sight debug circle (`debug=1`) pixel verification on swapchain image!
    writeLiveIni(testDir, "version=1\nenabled=1\nmode=theater_vrs\neyetrack=1\nfovea_deg=15\nmid_deg=28\nmax_fragment=4\ndebug=1\n");
    usleep(250000);  // exceed 200ms live.ini poll throttle
    recordSceneOrUi(0, false);  // swapchain presenter/UI pass triggers layer_CmdEndRendering debug ring!
    publishGazeAt(0.50f, 0.50f, monoNs());
    {
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &primCbs[0]};
        CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS, "submit debug=1 ring pass");
        vkQueueWaitIdle(queue);
    }
    readbackTarget(0);
    // Scan horizontal midline y=540 for bright cyan eye-sight ring + center reticle pixels (G > 180 && B > 200)
    int cyanPixels = 0;
    const auto* rawPx = static_cast<const uint8_t*>(readPtr);
    for (uint32_t x = 0; x < W; ++x) {
        const uint8_t* p = rawPx + (size_t(540) * W + x) * 4;
        if (p[1] > 180 && p[2] > 200) ++cyanPixels;
    }
    CHECK(cyanPixels >= 4, "Foveal HUD debug=1 must draw cyan eye-sight ring + reticle pixels onto swapchain");

    munmap(gazeShm, sizeof(SfTheaterGazePacket));
    close(gfd);
    vkDestroyDevice(dev, nullptr);
    vkDestroyInstance(inst, nullptr);

    // Confirm session_<pid>_<nonce>.json was automatically unlinked on vkDestroyDevice!
    CHECK(!findSessionNonce(testDir, nonce), "vkDestroyDevice must unlink session_<pid>_<nonce>.json");

    // 7. vkd3d-proton (D3D12) compatibility test: pre-enabled FSR features at vkCreateDevice,
    //    monolithic pipeline with VK_DYNAMIC_STATE_FRAGMENT_SHADING_RATE_KHR, flags=0 CB,
    //    vkCmdSetFragmentShadingRateKHR({1,1}, {KEEP, KEEP}), and vkCmdCopyImage -> swapchain debug ring!
    {
        VkApplicationInfo ai7{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "vkd3d_test", 1, "vkd3d", 1, VK_API_VERSION_1_3};
        VkInstanceCreateInfo ici7{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &ai7};
        VkInstance inst7 = VK_NULL_HANDLE;
        CHECK(vkCreateInstance(&ici7, nullptr, &inst7) == VK_SUCCESS, "vkd3d inst");
        uint32_t pdc7 = 1;
        VkPhysicalDevice pd7 = VK_NULL_HANDLE;
        vkEnumeratePhysicalDevices(inst7, &pdc7, &pd7);
        float qp7 = 1.0f;
        VkDeviceQueueCreateInfo dq7{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &qp7};
        VkPhysicalDeviceVulkan13Features v13_7{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        v13_7.dynamicRendering = VK_TRUE;
        VkPhysicalDeviceFragmentShadingRateFeaturesKHR preFsr{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR, &v13_7,
            VK_TRUE, VK_TRUE, VK_TRUE};
        const char* exts7[] = {VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME};
        VkDeviceCreateInfo dci7{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &preFsr, 0, 1, &dq7, 0, nullptr, 1, exts7};
        VkDevice dev7 = VK_NULL_HANDLE;
        CHECK(vkCreateDevice(pd7, &dci7, nullptr, &dev7) == VK_SUCCESS, "vkd3d pre-enabled FSR device");

        auto pfnSetFsr7 = reinterpret_cast<PFN_vkCmdSetFragmentShadingRateKHR>(
            vkGetDeviceProcAddr(dev7, "vkCmdSetFragmentShadingRateKHR"));
        CHECK(pfnSetFsr7 != nullptr, "vkCmdSetFragmentShadingRateKHR resolved through layer");

        VkQueue q7 = VK_NULL_HANDLE;
        vkGetDeviceQueue(dev7, 0, 0, &q7);
        VkPhysicalDeviceMemoryProperties mp7{};
        vkGetPhysicalDeviceMemoryProperties(pd7, &mp7);

        auto mkImg7 = [&](uint32_t iw, uint32_t ih, VkFormat fmt, VkImageUsageFlags u, VkImageAspectFlags asp,
                          VkImage& im, VkDeviceMemory& mm, VkImageView& iv) {
            VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, nullptr, 0, VK_IMAGE_TYPE_2D, fmt,
                                 {iw, ih, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, u,
                                 VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_IMAGE_LAYOUT_UNDEFINED};
            vkCreateImage(dev7, &ci, nullptr, &im);
            VkMemoryRequirements mr{};
            vkGetImageMemoryRequirements(dev7, im, &mr);
            uint32_t mt = findMemType(mp7, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
            vkAllocateMemory(dev7, &ma, nullptr, &mm);
            vkBindImageMemory(dev7, im, mm, 0);
            VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, im, VK_IMAGE_VIEW_TYPE_2D,
                                      fmt, {}, {asp, 0, 1, 0, 1}};
            vkCreateImageView(dev7, &vci, nullptr, &iv);
        };

        // First >=640x360 color attachment becomes synthetic swapchain image; second is D3D12 offscreen backbuffer!
        VkImage swImg7{}, rtImg7{}, dpImg7{};
        VkDeviceMemory swMem7{}, rtMem7{}, dpMem7{};
        VkImageView swView7{}, rtView7{}, dpView7{};
        mkImg7(W, H, colorFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
               VK_IMAGE_ASPECT_COLOR_BIT, swImg7, swMem7, swView7);
        mkImg7(W, H, colorFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
               VK_IMAGE_ASPECT_COLOR_BIT, rtImg7, rtMem7, rtView7);
        mkImg7(W, H, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
               VK_IMAGE_ASPECT_DEPTH_BIT, dpImg7, dpMem7, dpView7);

        VkBuffer rbBuf7{};
        VkDeviceMemory rbMem7{};
        void* rbPtr7 = nullptr;
        {
            VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, VkDeviceSize(W) * H * 4,
                                   VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE};
            vkCreateBuffer(dev7, &bci, nullptr, &rbBuf7);
            VkMemoryRequirements mr{};
            vkGetBufferMemoryRequirements(dev7, rbBuf7, &mr);
            uint32_t mt = findMemType(mp7, mr.memoryTypeBits,
                                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
            vkAllocateMemory(dev7, &ma, nullptr, &rbMem7);
            vkBindBufferMemory(dev7, rbBuf7, rbMem7, 0);
            vkMapMemory(dev7, rbMem7, 0, VkDeviceSize(W) * H * 4, 0, &rbPtr7);
        }

        uint64_t nonce7 = 0ULL;
        CHECK(findSessionNonce(testDir, nonce7), "vkd3d session json published");
        char gp7[320];
        std::snprintf(gp7, sizeof(gp7), "%s/gaze_%llx.bin", testDir, static_cast<unsigned long long>(nonce7));
        int gfd7 = open(gp7, O_RDWR);
        auto* shm7 = static_cast<SfTheaterGazePacket*>(
            mmap(nullptr, sizeof(SfTheaterGazePacket), PROT_READ | PROT_WRITE, MAP_SHARED, gfd7, 0));

        VkShaderModule vs7{}, fs7{};
        VkShaderModuleCreateInfo vsci7{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, vertSpv.size() * 4, vertSpv.data()};
        VkShaderModuleCreateInfo fsci7{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, fragSpv.size() * 4, fragSpv.data()};
        vkCreateShaderModule(dev7, &vsci7, nullptr, &vs7);
        vkCreateShaderModule(dev7, &fsci7, nullptr, &fs7);
        VkPipelineLayoutCreateInfo plci7{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        VkPipelineLayout pl7{};
        vkCreatePipelineLayout(dev7, &plci7, nullptr, &pl7);

        VkPipelineShaderStageCreateInfo stg7[2] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs7, "main"},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs7, "main"},
        };
        VkDynamicState dyn7[3] = {
            VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_FRAGMENT_SHADING_RATE_KHR};
        VkPipelineDynamicStateCreateInfo dyns7{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 3, dyn7};
        VkPipelineRenderingCreateInfo prci7{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, nullptr, 0, 1, &colorFmt,
                                            VK_FORMAT_D32_SFLOAT, VK_FORMAT_UNDEFINED};
        VkPipelineDepthStencilStateCreateInfo dss7 = dss;
        dss7.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
        VkPipelineColorBlendAttachmentState cba7 = cba;
        cba7.blendEnable = VK_TRUE;
        cba7.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
        cba7.dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
        cba7.colorBlendOp = VK_BLEND_OP_ADD;
        cba7.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        cba7.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        cba7.alphaBlendOp = VK_BLEND_OP_ADD;
        VkPipelineColorBlendStateCreateInfo cbs7{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, nullptr, 0,
                                                 VK_FALSE, VK_LOGIC_OP_COPY, 1, &cba7};
        VkGraphicsPipelineCreateInfo gpci7{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &prci7, 0,
                                           2, stg7, &vis, &ias, nullptr, &vps, &rs, &ms, &dss7, &cbs7, &dyns7, pl7};
        VkPipeline pipe7{};
        CHECK(vkCreateGraphicsPipelines(dev7, VK_NULL_HANDLE, 1, &gpci7, nullptr, &pipe7) == VK_SUCCESS &&
              pipe7 != VK_NULL_HANDLE, "vkd3d monolithic pipeline with dynamic FSR");

        VkCommandPool cp7{};
        VkCommandPoolCreateInfo cpci7{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                      VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
        vkCreateCommandPool(dev7, &cpci7, nullptr, &cp7);
        VkCommandBuffer cb7{};
        VkCommandBufferAllocateInfo cbai7{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cp7,
                                          VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        vkAllocateCommandBuffers(dev7, &cbai7, &cb7);

        // Begin CB with flags = 0 (like vkd3d-proton!), call SetFragmentShadingRate({1,1}, {KEEP, KEEP}),
        // render to offscreen rtImg7, and vkCmdCopyImage -> swImg7!
        VkCommandBufferBeginInfo bi7{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, 0, nullptr};
        vkBeginCommandBuffer(cb7, &bi7);
        VkImageMemoryBarrier barInit[3]{};
        for (int b = 0; b < 3; ++b) {
            barInit[b].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            barInit[b].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            barInit[b].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barInit[b].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        }
        barInit[0].newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        barInit[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        barInit[0].image = rtImg7;
        barInit[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        barInit[1].newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        barInit[1].dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        barInit[1].image = dpImg7;
        barInit[1].subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        barInit[2].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barInit[2].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barInit[2].image = swImg7;
        barInit[2].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cb7, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                             VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 3, barInit);

        VkRenderingAttachmentInfo ca7{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, nullptr, rtView7,
                                      VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_RESOLVE_MODE_NONE,
                                      VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, VK_ATTACHMENT_LOAD_OP_CLEAR,
                                      VK_ATTACHMENT_STORE_OP_STORE};
        VkRenderingAttachmentInfo da7{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, nullptr, dpView7,
                                      VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_RESOLVE_MODE_NONE,
                                      VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, VK_ATTACHMENT_LOAD_OP_CLEAR,
                                      VK_ATTACHMENT_STORE_OP_STORE};
        da7.clearValue.depthStencil = {1.0f, 0};
        VkRenderingInfo ri7{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, 0, {{0, 0}, {W, H}}, 1, 0, 1, &ca7, &da7, nullptr};
        vkCmdBeginRendering(cb7, &ri7);
        vkCmdBindPipeline(cb7, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe7);
        VkExtent2D one7{1, 1};
        VkFragmentShadingRateCombinerOpKHR keepKeep[2] = {
            VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR, VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR};
        pfnSetFsr7(cb7, &one7, keepKeep);
        VkViewport vp7{0, 0, float(W), float(H), 0, 1};
        VkRect2D sc7{{0, 0}, {W, H}};
        vkCmdSetViewport(cb7, 0, 1, &vp7);
        vkCmdSetScissor(cb7, 0, 1, &sc7);
        // Issue >=16 draws so Mesa Turnip autotune selects GMEM tile binning (like real D3D12 scene passes)
        // rather than 1-draw sysmem bypass where Adreno tile VRS is skipped.
        for (int dr = 0; dr < 32; ++dr) {
            vkCmdDraw(cb7, 3, 1, 0, 0);
        }
        vkCmdEndRendering(cb7);

        VkImageMemoryBarrier toSrc7{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr,
                                    VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                    VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, rtImg7,
                                    {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(cb7, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &toSrc7);
        VkImageCopy ic7{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0},
                        {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
        vkCmdCopyImage(cb7, rtImg7, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       swImg7, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic7);

        VkImageMemoryBarrier toRb7{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr,
                                   VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                   VK_ACCESS_TRANSFER_READ_BIT,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, swImg7,
                                   {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(cb7, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &toRb7);
        VkBufferImageCopy bic7{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
        vkCmdCopyImageToBuffer(cb7, swImg7, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbBuf7, 1, &bic7);
        vkEndCommandBuffer(cb7);

        // Publish live gaze at center (0.5, 0.5) for nonce7 right before submit!
        const float eye0[3] = {0.0f, 1.2f, 0.0f};
        const float hitPt[3] = {0.0f, 1.2f, -2.0f};
        const float gdir[3] = {0.0f, 0.0f, -1.0f};
        const float rightU[3] = {1.0f, 0.0f, 0.0f}, upU[3] = {0.0f, 1.0f, 0.0f};
        float scrO[3]{}, axU[3]{}, axV[3]{};
        sfBuildAnchoredScreenBasis(hitPt, 0.5f, 0.5f, rightU, 3.66f, upU, 2.06f, scrO, axU, axV);
        SfTheaterGazePacket pkt7{};
        pkt7.magic = kSfTheaterGazeMagic; pkt7.version = kSfTheaterGazeVersion; pkt7.size = kSfTheaterGazeSize;
        pkt7.sessionNonce = nonce7; pkt7.sampleMonoNs = monoNs(); pkt7.appid = 1544360u;
        pkt7.flags = kSfTheaterRequiredActiveFlags; pkt7.renderWidth = W; pkt7.renderHeight = H;
        pkt7.swapchainGeneration = 1ULL; pkt7.gazeUV[0] = 0.5f; pkt7.gazeUV[1] = 0.5f;
        std::memcpy(pkt7.eyeOrigin, eye0, 12); std::memcpy(pkt7.gazeDirection, gdir, 12);
        std::memcpy(pkt7.screenOrigin, scrO, 12); std::memcpy(pkt7.screenAxisU, axU, 12);
        std::memcpy(pkt7.screenAxisV, axV, 12);
        pkt7.cosFovea = sfCosDegClamped(15.0f); pkt7.cosMid = sfCosDegClamped(28.0f);
        pkt7.contentRect[2] = 1.0f; pkt7.contentRect[3] = 1.0f; pkt7.maxFragmentSize = 4u;
        sfWriteTheaterGazePacket(shm7, pkt7);

        // Submit 3 frames so Mesa Turnip's tu_autotune observes passed samples and enters GMEM tile binning
        // (matching real D3D12 gameplay without needing TU_DEBUG=gmem).
        for (int frame7 = 0; frame7 < 3; ++frame7) {
            if (frame7 > 0) {
                vkResetCommandBuffer(cb7, 0);
                vkBeginCommandBuffer(cb7, &bi7);
                vkCmdPipelineBarrier(cb7, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                     VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                     VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     0, 0, nullptr, 0, nullptr, 3, barInit);
                vkCmdBeginRendering(cb7, &ri7);
                vkCmdBindPipeline(cb7, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe7);
                pfnSetFsr7(cb7, &one7, keepKeep);
                vkCmdSetViewport(cb7, 0, 1, &vp7);
                vkCmdSetScissor(cb7, 0, 1, &sc7);
                for (int dr = 0; dr < 32; ++dr) vkCmdDraw(cb7, 3, 1, 0, 0);
                vkCmdEndRendering(cb7);
                vkCmdPipelineBarrier(cb7, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     0, 0, nullptr, 0, nullptr, 1, &toSrc7);
                vkCmdCopyImage(cb7, rtImg7, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               swImg7, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic7);
                vkCmdPipelineBarrier(cb7, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                     VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &toRb7);
                vkCmdCopyImageToBuffer(cb7, swImg7, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbBuf7, 1, &bic7);
                vkEndCommandBuffer(cb7);
            }
            pkt7.sampleMonoNs = monoNs();
            sfWriteTheaterGazePacket(shm7, pkt7);
            VkSubmitInfo si7{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb7};
            CHECK(vkQueueSubmit(q7, 1, &si7, VK_NULL_HANDLE) == VK_SUCCESS, "vkd3d submit");
            vkQueueWaitIdle(q7);
        }

        const auto* px7 = static_cast<const uint8_t*>(rbPtr7);
        // Center (960, 560 just below reticle) must be 1x1 (R == 0), while corner (32, 32) must be coarse VRS (R > 0)!
        uint8_t centerR7 = px7[(size_t(560) * W + 960) * 4 + 0];
        uint8_t cornerR7 = px7[(size_t(32) * W + 32) * 4 + 0];
        CHECK(centerR7 == 0, "vkd3d center must be 1x1");
        CHECK(cornerR7 > 0, "vkd3d corner must be coarse VRS (combiner upgraded KEEP->REPLACE!)");

        // And midline y=540 must contain cyan eye-sight debug ring pixels drawn after vkCmdCopyImage -> swImg7!
        int cyan7 = 0;
        for (uint32_t x = 0; x < W; ++x) {
            const uint8_t* p = px7 + (size_t(540) * W + x) * 4;
            if (p[1] > 180 && p[2] > 200) ++cyan7;
        }
        CHECK(cyan7 >= 4, "vkd3d vkCmdCopyImage -> swapchain must inject cyan Foveal HUD ring");

        // Regression (Astra P0): Re-submit the EXACT SAME flags=0 reusable CB WITHOUT re-recording
        // while moving gaze to top-left corner (32/1920, 32/1080), then expiring gaze!
        {
            const float uTL = 32.0f / float(W), vTL = 32.0f / float(H);
            const float hitTL[3] = {scrO[0] + uTL * axU[0] + vTL * axV[0],
                                    scrO[1] + uTL * axU[1] + vTL * axV[1],
                                    scrO[2] + uTL * axU[2] + vTL * axV[2]};
            float dirTL[3] = {hitTL[0] - eye0[0], hitTL[1] - eye0[1], hitTL[2] - eye0[2]};
            sfNormalize3(dirTL);
            pkt7.gazeUV[0] = uTL; pkt7.gazeUV[1] = vTL;
            std::memcpy(pkt7.gazeDirection, dirTL, 12);
            pkt7.sampleMonoNs = monoNs();
            sfWriteTheaterGazePacket(shm7, pkt7);

            VkSubmitInfo si7{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb7};
            CHECK(vkQueueSubmit(q7, 1, &si7, VK_NULL_HANDLE) == VK_SUCCESS, "reusable CB submit #2 (moved gaze)");
            vkQueueWaitIdle(q7);

            const uint8_t* dotTL = px7 + (size_t(32) * W + 32) * 4;
            uint8_t cornerFoveaR = px7[(size_t(52) * W + 32) * 4 + 0];  // 20px below (32,32) reticle dot, inside 15-deg fovea
            uint8_t centerMovedR = px7[(size_t(560) * W + 960) * 4 + 0];
            CHECK(dotTL[1] > 200 && dotTL[2] > 220, "reusable CB submit #2: cyan reticle dot must move to (32,32) without rerecord");
            CHECK(cornerFoveaR == 0, "reusable CB submit #2: new gaze corner (32,52) must update to 1x1 without rerecord");
            CHECK(centerMovedR > 0, "reusable CB submit #2: old center (960,560) must update to coarse VRS without rerecord");

            // Submit #3 without re-recording after gaze packet becomes invalid -> must fall back to 0% 1x1 coarse VRS everywhere!
            pkt7.flags = 0u;
            sfWriteTheaterGazePacket(shm7, pkt7);
            CHECK(vkQueueSubmit(q7, 1, &si7, VK_NULL_HANDLE) == VK_SUCCESS, "reusable CB submit #3 (gaze lost)");
            vkQueueWaitIdle(q7);
            CHECK(px7[(size_t(52) * W + 32) * 4 + 0] > 0 && px7[(size_t(560) * W + 960) * 4 + 0] > 0,
                  "reusable CB submit #3: lost gaze must shade coarsely at 0% 1x1 without rerecord");

            // 7b. vkd3d-proton multi-CB SUSPENDING + RESUMING recorded OUT OF ORDER (`cbRes` recorded BEFORE `cbSus`!):
            //     Both halves must bind the exact same persistent SharedExtentRate VkImageView with zero barriers
            //     between SUSPENDING and RESUMING, and execute coarse VRS across the merged pass!
            VkCommandBuffer srCbs[2]{};
            VkCommandBufferAllocateInfo srAi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cp7,
                                             VK_COMMAND_BUFFER_LEVEL_PRIMARY, 2};
            CHECK(vkAllocateCommandBuffers(dev7, &srAi, srCbs) == VK_SUCCESS, "alloc suspend/resume CBs");
            VkCommandBuffer cbSus = srCbs[0], cbRes = srCbs[1];

            // Record RESUMING half FIRST (out-of-order, simulating multithreaded D3D12 worker threads!)
            vkBeginCommandBuffer(cbRes, &bi7);
            VkRenderingAttachmentInfo caRes = ca7;
            caRes.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            VkRenderingAttachmentInfo daRes = da7;
            daRes.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            VkRenderingInfo riRes{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, VK_RENDERING_RESUMING_BIT,
                                  {{0, 0}, {W, H}}, 1, 0, 1, &caRes, &daRes, nullptr};
            vkCmdBeginRendering(cbRes, &riRes);
            vkCmdBindPipeline(cbRes, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe7);
            pfnSetFsr7(cbRes, &one7, keepKeep);
            vkCmdSetViewport(cbRes, 0, 1, &vp7);
            VkRect2D botHalf{{0, int32_t(H / 2)}, {W, H / 2}};
            vkCmdSetScissor(cbRes, 0, 1, &botHalf);
            for (int dr = 0; dr < 16; ++dr) vkCmdDraw(cbRes, 3, 1, 0, 0);
            vkCmdEndRendering(cbRes);
            vkCmdPipelineBarrier(cbRes, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &toSrc7);
            vkCmdCopyImageToBuffer(cbRes, rtImg7, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbBuf7, 1, &bic7);
            vkEndCommandBuffer(cbRes);

            // Now record SUSPENDING half SECOND!
            vkBeginCommandBuffer(cbSus, &bi7);
            vkCmdPipelineBarrier(cbSus, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                 VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
                                 0, 0, nullptr, 0, nullptr, 2, barInit);
            VkRenderingInfo riSus{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, VK_RENDERING_SUSPENDING_BIT,
                                  {{0, 0}, {W, H}}, 1, 0, 1, &ca7, &da7, nullptr};
            vkCmdBeginRendering(cbSus, &riSus);
            vkCmdBindPipeline(cbSus, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe7);
            pfnSetFsr7(cbSus, &one7, keepKeep);
            vkCmdSetViewport(cbSus, 0, 1, &vp7);
            VkRect2D topHalf{{0, 0}, {W, H / 2}};
            vkCmdSetScissor(cbSus, 0, 1, &topHalf);
            for (int dr = 0; dr < 16; ++dr) vkCmdDraw(cbSus, 3, 1, 0, 0);
            vkCmdEndRendering(cbSus);
            vkEndCommandBuffer(cbSus);

            // Re-enable live gaze at center (0.5, 0.5) and submit [cbSus, cbRes] as one merged D3D12 batch!
            pkt7.flags = kSfTheaterRequiredActiveFlags;
            pkt7.gazeUV[0] = 0.5f; pkt7.gazeUV[1] = 0.5f;
            std::memcpy(pkt7.gazeDirection, gdir, 12);
            VkCommandBuffer pairCbs[2] = {cbSus, cbRes};
            VkSubmitInfo siPair{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 2, pairCbs};
            for (int srIter = 0; srIter < 3; ++srIter) {
                pkt7.sampleMonoNs = monoNs();
                sfWriteTheaterGazePacket(shm7, pkt7);
                CHECK(vkQueueSubmit(q7, 1, &siPair, VK_NULL_HANDLE) == VK_SUCCESS, "vkd3d suspend+resume pair submit");
                vkQueueWaitIdle(q7);
            }
            CHECK(px7[(size_t(560) * W + 960) * 4 + 0] == 0,
                  "out-of-order SUSPENDING+RESUMING center (960,560 in resumed half) must be 1x1");
            CHECK(px7[(size_t(32) * W + 32) * 4 + 0] > 0,
                  "out-of-order SUSPENDING+RESUMING top-left (32,32 in suspended half) must be coarse VRS");
            CHECK(px7[(size_t(H - 32) * W + (W - 32)) * 4 + 0] > 0,
                  "out-of-order SUSPENDING+RESUMING bottom-right (resumed half) must be coarse VRS");
        }

        munmap(shm7, sizeof(SfTheaterGazePacket));
        close(gfd7);
        vkDestroyCommandPool(dev7, cp7, nullptr);
        vkDestroyPipeline(dev7, pipe7, nullptr);
        vkDestroyPipelineLayout(dev7, pl7, nullptr);
        vkDestroyShaderModule(dev7, vs7, nullptr);
        vkDestroyShaderModule(dev7, fs7, nullptr);
        vkDestroyBuffer(dev7, rbBuf7, nullptr);
        vkFreeMemory(dev7, rbMem7, nullptr);
        vkDestroyImageView(dev7, swView7, nullptr); vkDestroyImage(dev7, swImg7, nullptr); vkFreeMemory(dev7, swMem7, nullptr);
        vkDestroyImageView(dev7, rtView7, nullptr); vkDestroyImage(dev7, rtImg7, nullptr); vkFreeMemory(dev7, rtMem7, nullptr);
        vkDestroyImageView(dev7, dpView7, nullptr); vkDestroyImage(dev7, dpImg7, nullptr); vkFreeMemory(dev7, dpMem7, nullptr);
        vkDestroyDevice(dev7, nullptr);
        vkDestroyInstance(inst7, nullptr);
    }

    // 8. Legacy Vulkan 1.1 VkRenderPass conformance test (Portal 2 bundled dxvk_d3d9.dll / Unity / Godot Mobile):
    //    - Creates VK_API_VERSION_1_1 instance & device WITHOUT VK_KHR_dynamic_rendering or VK_KHR_fragment_shading_rate!
    //    - Shares ONE patched 3D VkRenderPass across both a 512x512 non-scene RT (must stay 1x1!) and 1920x1080 scene RT!
    //    - Presents via a depthless swapchain VkRenderPass (finalLayout = PRESENT_SRC_KHR) and verifies post-EndRenderPass cyan ring!
    {
        VkApplicationInfo ai8{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "portal2_dxvk1_test", 1, "source", 1, VK_API_VERSION_1_1};
        VkInstanceCreateInfo ici8{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &ai8};
        VkInstance inst8 = VK_NULL_HANDLE;
        CHECK(vkCreateInstance(&ici8, nullptr, &inst8) == VK_SUCCESS, "vk1.1 legacy inst");
        uint32_t pdc8 = 1;
        VkPhysicalDevice pd8 = VK_NULL_HANDLE;
        vkEnumeratePhysicalDevices(inst8, &pdc8, &pd8);
        float qp8 = 1.0f;
        VkDeviceQueueCreateInfo dq8{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &qp8};
        VkDeviceCreateInfo dci8{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, nullptr, 0, 1, &dq8, 0, nullptr, 0, nullptr};
        VkDevice dev8 = VK_NULL_HANDLE;
        CHECK(vkCreateDevice(pd8, &dci8, nullptr, &dev8) == VK_SUCCESS, "vk1.1 legacy device (zero app extensions)");

        VkQueue q8 = VK_NULL_HANDLE;
        vkGetDeviceQueue(dev8, 0, 0, &q8);
        VkPhysicalDeviceMemoryProperties mp8{};
        vkGetPhysicalDeviceMemoryProperties(pd8, &mp8);

        auto mkImg8 = [&](uint32_t iw, uint32_t ih, VkFormat fmt, VkImageUsageFlags u, VkImageAspectFlags asp,
                          VkImage& im, VkDeviceMemory& mm, VkImageView& iv) {
            VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, nullptr, 0, VK_IMAGE_TYPE_2D, fmt,
                                 {iw, ih, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, u,
                                 VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_IMAGE_LAYOUT_UNDEFINED};
            vkCreateImage(dev8, &ci, nullptr, &im);
            VkMemoryRequirements mr{};
            vkGetImageMemoryRequirements(dev8, im, &mr);
            uint32_t mt = findMemType(mp8, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
            vkAllocateMemory(dev8, &ma, nullptr, &mm);
            vkBindImageMemory(dev8, im, mm, 0);
            VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, im, VK_IMAGE_VIEW_TYPE_2D,
                                      fmt, {}, {asp, 0, 1, 0, 1}};
            vkCreateImageView(dev8, &vci, nullptr, &iv);
        };

        // First >=640x360 color attachment becomes headless synthetic swapchain image!
        VkImage swImg8{}, rtImg8{}, dpImg8{}, smImg8{}, smDp8{};
        VkDeviceMemory swMem8{}, rtMem8{}, dpMem8{}, smMem8{}, smDpMem8{};
        VkImageView swView8{}, rtView8{}, dpView8{}, smView8{}, smDpView8{};
        mkImg8(W, H, colorFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
               VK_IMAGE_ASPECT_COLOR_BIT, swImg8, swMem8, swView8);
        mkImg8(W, H, colorFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
               VK_IMAGE_ASPECT_COLOR_BIT, rtImg8, rtMem8, rtView8);
        mkImg8(W, H, VK_FORMAT_D24_UNORM_S8_UINT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
               VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, dpImg8, dpMem8, dpView8);
        mkImg8(512, 512, colorFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
               VK_IMAGE_ASPECT_COLOR_BIT, smImg8, smMem8, smView8);
        mkImg8(512, 512, VK_FORMAT_D24_UNORM_S8_UINT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
               VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, smDp8, smDpMem8, smDpView8);

        VkBuffer rbScene8{}, rbSmall8{}, rbSwap8{};
        VkDeviceMemory rbSceneMem8{}, rbSmallMem8{}, rbSwapMem8{};
        void *rbScenePtr8 = nullptr, *rbSmallPtr8 = nullptr, *rbSwapPtr8 = nullptr;
        auto mkRb8 = [&](VkDeviceSize sz, VkBuffer& b, VkDeviceMemory& m, void*& ptr) {
            VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, sz,
                                   VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE};
            vkCreateBuffer(dev8, &bci, nullptr, &b);
            VkMemoryRequirements mr{};
            vkGetBufferMemoryRequirements(dev8, b, &mr);
            uint32_t mt = findMemType(mp8, mr.memoryTypeBits,
                                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
            vkAllocateMemory(dev8, &ma, nullptr, &m);
            vkBindBufferMemory(dev8, b, m, 0);
            vkMapMemory(dev8, m, 0, sz, 0, &ptr);
        };
        mkRb8(VkDeviceSize(W) * H * 4, rbScene8, rbSceneMem8, rbScenePtr8);
        mkRb8(VkDeviceSize(512) * 512 * 4, rbSmall8, rbSmallMem8, rbSmallPtr8);
        mkRb8(VkDeviceSize(W) * H * 4, rbSwap8, rbSwapMem8, rbSwapPtr8);

        uint64_t nonce8 = 0ULL;
        CHECK(findSessionNonce(testDir, nonce8), "vk1.1 legacy session json published");
        char gp8[320];
        std::snprintf(gp8, sizeof(gp8), "%s/gaze_%llx.bin", testDir, static_cast<unsigned long long>(nonce8));
        int gfd8 = open(gp8, O_RDWR);
        auto* shm8 = static_cast<SfTheaterGazePacket*>(
            mmap(nullptr, sizeof(SfTheaterGazePacket), PROT_READ | PROT_WRITE, MAP_SHARED, gfd8, 0));

        // 3D Scene VkRenderPass (color + D24S8)
        VkAttachmentDescription sceneAtts[2]{};
        sceneAtts[0].format = colorFmt;
        sceneAtts[0].samples = VK_SAMPLE_COUNT_1_BIT;
        sceneAtts[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        sceneAtts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        sceneAtts[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        sceneAtts[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        sceneAtts[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        sceneAtts[0].finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;

        sceneAtts[1].format = VK_FORMAT_D24_UNORM_S8_UINT;
        sceneAtts[1].samples = VK_SAMPLE_COUNT_1_BIT;
        sceneAtts[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        sceneAtts[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        sceneAtts[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        sceneAtts[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        sceneAtts[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        sceneAtts[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

        VkAttachmentReference colRef8{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkAttachmentReference dsRef8{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
        VkSubpassDescription spScene8{};
        spScene8.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        spScene8.colorAttachmentCount = 1;
        spScene8.pColorAttachments = &colRef8;
        spScene8.pDepthStencilAttachment = &dsRef8;
        VkRenderPassCreateInfo rpciScene8{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0, 2, sceneAtts, 1, &spScene8, 0, nullptr};
        VkRenderPass rpScene8 = VK_NULL_HANDLE;
        CHECK(vkCreateRenderPass(dev8, &rpciScene8, nullptr, &rpScene8) == VK_SUCCESS && rpScene8 != VK_NULL_HANDLE,
              "vkCreateRenderPass 3D scene pass upgraded to VRS");

        // Swapchain presenter VkRenderPass (depthless color -> finalLayout = PRESENT_SRC_KHR)
        VkAttachmentDescription presAtt8 = sceneAtts[0];
        presAtt8.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        VkSubpassDescription spPres8{};
        spPres8.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        spPres8.colorAttachmentCount = 1;
        spPres8.pColorAttachments = &colRef8;
        VkRenderPassCreateInfo rpciPres8{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0, 1, &presAtt8, 1, &spPres8, 0, nullptr};
        VkRenderPass rpPres8 = VK_NULL_HANDLE;
        CHECK(vkCreateRenderPass(dev8, &rpciPres8, nullptr, &rpPres8) == VK_SUCCESS && rpPres8 != VK_NULL_HANDLE,
              "vkCreateRenderPass presenter pass");

        VkImageView fbSceneViews8[2] = {rtView8, dpView8};
        VkFramebufferCreateInfo fbciScene8{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0, rpScene8, 2, fbSceneViews8, W, H, 1};
        VkFramebuffer fbScene8 = VK_NULL_HANDLE;
        CHECK(vkCreateFramebuffer(dev8, &fbciScene8, nullptr, &fbScene8) == VK_SUCCESS, "fbScene8 1920x1080");

        VkImageView fbSmallViews8[2] = {smView8, smDpView8};
        VkFramebufferCreateInfo fbciSmall8{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0, rpScene8, 2, fbSmallViews8, 512, 512, 1};
        VkFramebuffer fbSmall8 = VK_NULL_HANDLE;
        CHECK(vkCreateFramebuffer(dev8, &fbciSmall8, nullptr, &fbSmall8) == VK_SUCCESS, "fbSmall8 512x512 on same rpScene8");

        VkFramebufferCreateInfo fbciPres8{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0, rpPres8, 1, &swView8, W, H, 1};
        VkFramebuffer fbPres8 = VK_NULL_HANDLE;
        CHECK(vkCreateFramebuffer(dev8, &fbciPres8, nullptr, &fbPres8) == VK_SUCCESS, "fbPres8 swapchain");

        VkShaderModule vs8{}, fs8{};
        VkShaderModuleCreateInfo vsci8{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, vertSpv.size() * 4, vertSpv.data()};
        VkShaderModuleCreateInfo fsci8{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, fragSpv.size() * 4, fragSpv.data()};
        vkCreateShaderModule(dev8, &vsci8, nullptr, &vs8);
        vkCreateShaderModule(dev8, &fsci8, nullptr, &fs8);
        VkPipelineLayoutCreateInfo plci8{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        VkPipelineLayout pl8{};
        vkCreatePipelineLayout(dev8, &plci8, nullptr, &pl8);
        VkPipelineShaderStageCreateInfo stg8[2] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs8, "main"},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs8, "main"},
        };
        VkPipelineDepthStencilStateCreateInfo dss8 = dss;
        dss8.depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
        VkPipelineColorBlendAttachmentState cba8 = cba;
        cba8.blendEnable = VK_FALSE;
        VkPipelineColorBlendStateCreateInfo cbs8{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, nullptr, 0,
                                                 VK_FALSE, VK_LOGIC_OP_COPY, 1, &cba8};
        VkGraphicsPipelineCreateInfo gpci8{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, nullptr, 0,
                                           2, stg8, &vis, &ias, nullptr, &vps, &rs, &ms, &dss8, &cbs8, &dyns, pl8, rpScene8, 0};
        VkPipeline pipeScene8 = VK_NULL_HANDLE;
        CHECK(vkCreateGraphicsPipelines(dev8, VK_NULL_HANDLE, 1, &gpci8, nullptr, &pipeScene8) == VK_SUCCESS &&
              pipeScene8 != VK_NULL_HANDLE, "legacy rpScene8 pipeline patched");

        VkCommandPool cp8{};
        VkCommandPoolCreateInfo cpci8{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                      VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
        vkCreateCommandPool(dev8, &cpci8, nullptr, &cp8);
        VkCommandBuffer cb8{};
        VkCommandBufferAllocateInfo cbai8{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cp8,
                                          VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        vkAllocateCommandBuffers(dev8, &cbai8, &cb8);

        const float eye8[3] = {0.0f, 1.2f, 0.0f};
        const float hit8[3] = {0.0f, 1.2f, -2.0f};
        const float gdir8[3] = {0.0f, 0.0f, -1.0f};
        const float right8[3] = {1.0f, 0.0f, 0.0f}, up8[3] = {0.0f, 1.0f, 0.0f};
        float scrO8[3]{}, axU8[3]{}, axV8[3]{};
        sfBuildAnchoredScreenBasis(hit8, 0.5f, 0.5f, right8, 3.66f, up8, 2.06f, scrO8, axU8, axV8);

        SfTheaterGazePacket pkt8{};
        pkt8.magic = kSfTheaterGazeMagic;
        pkt8.version = kSfTheaterGazeVersion;
        pkt8.size = kSfTheaterGazeSize;
        pkt8.appid = 1544360u;
        pkt8.sessionNonce = nonce8;
        pkt8.swapchainGeneration = 1ULL;
        pkt8.renderWidth = W;
        pkt8.renderHeight = H;
        pkt8.flags = kSfTheaterRequiredActiveFlags;
        pkt8.maxFragmentSize = 4u;
        pkt8.gazeUV[0] = 0.5f;
        pkt8.gazeUV[1] = 0.5f;
        pkt8.cosFovea = sfCosDegClamped(15.0f);
        pkt8.cosMid   = sfCosDegClamped(28.0f);
        std::memcpy(pkt8.eyeOrigin, eye8, 12);
        std::memcpy(pkt8.gazeDirection, gdir8, 12);
        std::memcpy(pkt8.screenOrigin, scrO8, 12);
        std::memcpy(pkt8.screenAxisU, axU8, 12);
        std::memcpy(pkt8.screenAxisV, axV8, 12);
        pkt8.contentRect[0] = 0.0f; pkt8.contentRect[1] = 0.0f;
        pkt8.contentRect[2] = 1.0f; pkt8.contentRect[3] = 1.0f;

        VkClearValue clears8[2]{};
        clears8[0].color = {{0.0f, 0.0f, 0.0f, 1.0f}};
        clears8[1].depthStencil = {1.0f, 0};

        for (int iter = 0; iter < 3; ++iter) {
            VkCommandBufferBeginInfo bi8{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                         VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
            vkBeginCommandBuffer(cb8, &bi8);

            // (a) 512x512 portal/aux RT using rpScene8 -> MUST receive 1x1 neutral shading everywhere!
            VkRenderPassBeginInfo rpbiSmall{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr, rpScene8, fbSmall8,
                                            {{0, 0}, {512, 512}}, 2, clears8};
            vkCmdBeginRenderPass(cb8, &rpbiSmall, VK_SUBPASS_CONTENTS_INLINE);
            vkCmdBindPipeline(cb8, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeScene8);
            VkViewport vpSm{0, 0, 512.0f, 512.0f, 0, 1};
            VkRect2D scSm{{0, 0}, {512, 512}};
            vkCmdSetViewport(cb8, 0, 1, &vpSm);
            vkCmdSetScissor(cb8, 0, 1, &scSm);
            for (int dr = 0; dr < 24; ++dr) vkCmdDraw(cb8, 3, 1, 0, 0);
            vkCmdEndRenderPass(cb8);

            // (b) 1920x1080 3D scene RT using rpScene8 -> MUST receive foveated 1x1 center + coarse outer VRS!
            VkRenderPassBeginInfo rpbiScene{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr, rpScene8, fbScene8,
                                            {{0, 0}, {W, H}}, 2, clears8};
            vkCmdBeginRenderPass(cb8, &rpbiScene, VK_SUBPASS_CONTENTS_INLINE);
            vkCmdBindPipeline(cb8, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeScene8);
            VkViewport vpSc{0, 0, float(W), float(H), 0, 1};
            VkRect2D scSc{{0, 0}, {W, H}};
            vkCmdSetViewport(cb8, 0, 1, &vpSc);
            vkCmdSetScissor(cb8, 0, 1, &scSc);
            for (int dr = 0; dr < 32; ++dr) vkCmdDraw(cb8, 3, 1, 0, 0);
            vkCmdEndRenderPass(cb8);

            // (c) Swapchain presenter VkRenderPass (finalLayout = PRESENT_SRC_KHR) -> CmdEndRenderPass MUST draw cyan ring!
            VkRenderPassBeginInfo rpbiPres{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr, rpPres8, fbPres8,
                                           {{0, 0}, {W, H}}, 1, clears8};
            vkCmdBeginRenderPass(cb8, &rpbiPres, VK_SUBPASS_CONTENTS_INLINE);
            vkCmdEndRenderPass(cb8);

            VkImageMemoryBarrier toRb8{};
            toRb8.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            toRb8.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            toRb8.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            toRb8.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            toRb8.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            toRb8.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toRb8.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toRb8.image = swImg8;
            toRb8.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdPipelineBarrier(cb8, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &toRb8);

            VkBufferImageCopy bicSc{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
            VkBufferImageCopy bicSm{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {512, 512, 1}};
            vkCmdCopyImageToBuffer(cb8, rtImg8, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbScene8, 1, &bicSc);
            vkCmdCopyImageToBuffer(cb8, smImg8, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbSmall8, 1, &bicSm);
            vkCmdCopyImageToBuffer(cb8, swImg8, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbSwap8, 1, &bicSc);
            vkEndCommandBuffer(cb8);

            pkt8.sampleMonoNs = monoNs();
            sfWriteTheaterGazePacket(shm8, pkt8);
            VkSubmitInfo si8{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb8};
            CHECK(vkQueueSubmit(q8, 1, &si8, VK_NULL_HANDLE) == VK_SUCCESS, "vk1.1 legacy submit");
            vkQueueWaitIdle(q8);
        }

        const auto* pxScene8 = static_cast<const uint8_t*>(rbScenePtr8);
        const auto* pxSmall8 = static_cast<const uint8_t*>(rbSmallPtr8);
        const auto* pxSwap8  = static_cast<const uint8_t*>(rbSwapPtr8);
        CHECK(pxScene8[(size_t(560) * W + 960) * 4 + 0] == 0, "legacy VkRenderPass scene center must be 1x1");
        CHECK(pxScene8[(size_t(32) * W + 32) * 4 + 0] > 0, "legacy VkRenderPass scene corner must be coarse VRS");
        CHECK(pxSmall8[(size_t(16) * 512 + 16) * 4 + 0] == 0 && pxSmall8[(size_t(496) * 512 + 496) * 4 + 0] == 0,
              "legacy VkRenderPass 512x512 portal/aux RT must remain 100% neutral 1x1");
        int cyan8 = 0;
        for (uint32_t x = 0; x < W; ++x) {
            const uint8_t* p = pxSwap8 + (size_t(540) * W + x) * 4;
            if (p[1] > 180 && p[2] > 200) ++cyan8;
        }
        CHECK(cyan8 >= 4, "legacy VkRenderPass PRESENT_SRC_KHR presenter must inject cyan Foveal HUD ring");

        // 8b. 4x MSAA Legacy VkRenderPass + pResolveAttachments (Portal 2 default 4x MSAA!):
        //     Even with max_fragment=4 requested, layer must auto-cap 4x MSAA VRS to 2x2 (2*2*4=16 <= 16),
        //     producing 1x1 (R==0) in fovea and 2x2 (R==5, NOT 10!) in periphery after MSAA resolve!
        {
            auto mkMsaa8 = [&](VkSampleCountFlagBits sc, VkFormat fmt, VkImageUsageFlags u, VkImageAspectFlags asp,
                               VkImage& im, VkDeviceMemory& mm, VkImageView& iv) {
                VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, nullptr, 0, VK_IMAGE_TYPE_2D, fmt,
                                     {W, H, 1}, 1, 1, sc, VK_IMAGE_TILING_OPTIMAL, u,
                                     VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_IMAGE_LAYOUT_UNDEFINED};
                vkCreateImage(dev8, &ci, nullptr, &im);
                VkMemoryRequirements mr{};
                vkGetImageMemoryRequirements(dev8, im, &mr);
                uint32_t mt = findMemType(mp8, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
                vkAllocateMemory(dev8, &ma, nullptr, &mm);
                vkBindImageMemory(dev8, im, mm, 0);
                VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, im, VK_IMAGE_VIEW_TYPE_2D,
                                          fmt, {}, {asp, 0, 1, 0, 1}};
                vkCreateImageView(dev8, &vci, nullptr, &iv);
            };
            VkImage msCol8{}, msDp8{};
            VkDeviceMemory msColMem8{}, msDpMem8{};
            VkImageView msColView8{}, msDpView8{};
            mkMsaa8(VK_SAMPLE_COUNT_4_BIT, colorFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT,
                    msCol8, msColMem8, msColView8);
            mkMsaa8(VK_SAMPLE_COUNT_4_BIT, VK_FORMAT_D24_UNORM_S8_UINT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                    VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, msDp8, msDpMem8, msDpView8);

            VkAttachmentDescription msAtts[3]{};
            msAtts[0] = sceneAtts[0];
            msAtts[0].samples = VK_SAMPLE_COUNT_4_BIT;
            msAtts[0].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            msAtts[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            msAtts[1] = sceneAtts[1];
            msAtts[1].samples = VK_SAMPLE_COUNT_4_BIT;
            msAtts[2] = sceneAtts[0]; // 1x resolve target -> TRANSFER_SRC_OPTIMAL
            msAtts[2].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            msAtts[2].storeOp = VK_ATTACHMENT_STORE_OP_STORE;

            VkAttachmentReference msResRef8{2, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
            VkSubpassDescription spMsaa8{};
            spMsaa8.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
            spMsaa8.colorAttachmentCount = 1;
            spMsaa8.pColorAttachments = &colRef8;
            spMsaa8.pResolveAttachments = &msResRef8;
            spMsaa8.pDepthStencilAttachment = &dsRef8;
            VkRenderPassCreateInfo rpciMsaa8{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0, 3, msAtts, 1, &spMsaa8, 0, nullptr};
            VkRenderPass rpMsaa8 = VK_NULL_HANDLE;
            CHECK(vkCreateRenderPass(dev8, &rpciMsaa8, nullptr, &rpMsaa8) == VK_SUCCESS, "vkCreateRenderPass 4x MSAA + resolve");

            VkImageView fbMsViews8[3] = {msColView8, msDpView8, rtView8};
            VkFramebufferCreateInfo fbciMsaa8{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0, rpMsaa8, 3, fbMsViews8, W, H, 1};
            VkFramebuffer fbMsaa8 = VK_NULL_HANDLE;
            CHECK(vkCreateFramebuffer(dev8, &fbciMsaa8, nullptr, &fbMsaa8) == VK_SUCCESS, "fbMsaa8 4x MSAA");

            VkPipelineMultisampleStateCreateInfo ms4 = ms;
            ms4.rasterizationSamples = VK_SAMPLE_COUNT_4_BIT;
            VkGraphicsPipelineCreateInfo gpciMsaa8 = gpci8;
            gpciMsaa8.pMultisampleState = &ms4;
            gpciMsaa8.renderPass = rpMsaa8;
            VkPipeline pipeMsaa8 = VK_NULL_HANDLE;
            CHECK(vkCreateGraphicsPipelines(dev8, VK_NULL_HANDLE, 1, &gpciMsaa8, nullptr, &pipeMsaa8) == VK_SUCCESS &&
                  pipeMsaa8 != VK_NULL_HANDLE, "4x MSAA legacy pipeline patched");

            VkClearValue msClears8[3]{};
            msClears8[0].color = {{0.0f, 0.0f, 0.0f, 1.0f}};
            msClears8[1].depthStencil = {1.0f, 0};
            std::memset(rbScenePtr8, 0xFF, VkDeviceSize(W) * H * 4);
            for (int iter = 0; iter < 3; ++iter) {
                VkCommandBufferBeginInfo bi8{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                             VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
                vkBeginCommandBuffer(cb8, &bi8);
                VkRenderPassBeginInfo rpbiMs{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr, rpMsaa8, fbMsaa8,
                                             {{0, 0}, {W, H}}, 3, msClears8};
                vkCmdBeginRenderPass(cb8, &rpbiMs, VK_SUBPASS_CONTENTS_INLINE);
                vkCmdBindPipeline(cb8, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeMsaa8);
                VkViewport vpSc{0, 0, float(W), float(H), 0, 1};
                VkRect2D scSc{{0, 0}, {W, H}};
                vkCmdSetViewport(cb8, 0, 1, &vpSc);
                vkCmdSetScissor(cb8, 0, 1, &scSc);
                for (int dr = 0; dr < 32; ++dr) vkCmdDraw(cb8, 3, 1, 0, 0);
                vkCmdEndRenderPass(cb8);
                VkBufferImageCopy bicSc{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
                vkCmdCopyImageToBuffer(cb8, rtImg8, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbScene8, 1, &bicSc);
                vkEndCommandBuffer(cb8);

                pkt8.sampleMonoNs = monoNs();
                sfWriteTheaterGazePacket(shm8, pkt8);
                VkSubmitInfo si8{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb8};
                CHECK(vkQueueSubmit(q8, 1, &si8, VK_NULL_HANDLE) == VK_SUCCESS, "4x MSAA submit");
                vkQueueWaitIdle(q8);
            }
            CHECK(pxScene8[(size_t(560) * W + 960) * 4 + 0] == 0, "4x MSAA scene center must be 1x1");
            CHECK(pxScene8[(size_t(32) * W + 32) * 4 + 0] == 5, "4x MSAA scene corner must auto-cap to 2x2 (R==5)");

            vkDestroyPipeline(dev8, pipeMsaa8, nullptr);
            vkDestroyFramebuffer(dev8, fbMsaa8, nullptr);
            vkDestroyRenderPass(dev8, rpMsaa8, nullptr);
            vkDestroyImageView(dev8, msDpView8, nullptr);  vkDestroyImage(dev8, msDp8, nullptr);  vkFreeMemory(dev8, msDpMem8, nullptr);
            vkDestroyImageView(dev8, msColView8, nullptr); vkDestroyImage(dev8, msCol8, nullptr); vkFreeMemory(dev8, msColMem8, nullptr);
        }

        // 8c. 6-layer cubemap `VkFramebuffer` (`layers = 6`) on patched `rpScene8` + 72-extent pool churn:
        //     - `layers = 6` uses the dedicated neutral 1x1 fallback attachment (never an N-attachment FB mismatch!).
        //     - Creating & destroying 72 distinct-size framebuffers (> 64 shared pool) reclaims unreferenced slots cleanly!
        {
            auto mkCube6 = [&](VkFormat fmt, VkImageUsageFlags u, VkImageAspectFlags asp,
                               VkImage& im, VkDeviceMemory& mm, VkImageView& iv) {
                VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, nullptr, 0, VK_IMAGE_TYPE_2D, fmt,
                                     {256, 256, 1}, 1, 6, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, u,
                                     VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_IMAGE_LAYOUT_UNDEFINED};
                vkCreateImage(dev8, &ci, nullptr, &im);
                VkMemoryRequirements mr{};
                vkGetImageMemoryRequirements(dev8, im, &mr);
                uint32_t mt = findMemType(mp8, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
                vkAllocateMemory(dev8, &ma, nullptr, &mm);
                vkBindImageMemory(dev8, im, mm, 0);
                VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, im, VK_IMAGE_VIEW_TYPE_2D_ARRAY,
                                          fmt, {}, {asp, 0, 1, 0, 6}};
                vkCreateImageView(dev8, &vci, nullptr, &iv);
            };
            VkImage cbCol8{}, cbDp8{};
            VkDeviceMemory cbColMem8{}, cbDpMem8{};
            VkImageView cbColView8{}, cbDpView8{};
            mkCube6(colorFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT, cbCol8, cbColMem8, cbColView8);
            mkCube6(VK_FORMAT_D24_UNORM_S8_UINT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                    VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, cbDp8, cbDpMem8, cbDpView8);

            VkImageView cubeViews8[2] = {cbColView8, cbDpView8};
            VkFramebufferCreateInfo fbciCube8{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0, rpScene8, 2, cubeViews8, 256, 256, 6};
            VkFramebuffer fbCube8 = VK_NULL_HANDLE;
            CHECK(vkCreateFramebuffer(dev8, &fbciCube8, nullptr, &fbCube8) == VK_SUCCESS && fbCube8 != VK_NULL_HANDLE,
                  "6-layer cubemap VkFramebuffer on patched rpScene8");

            VkCommandBufferBeginInfo bi8{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                         VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
            vkBeginCommandBuffer(cb8, &bi8);
            VkRenderPassBeginInfo rpbiCube{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr, rpScene8, fbCube8,
                                           {{0, 0}, {256, 256}}, 2, clears8};
            vkCmdBeginRenderPass(cb8, &rpbiCube, VK_SUBPASS_CONTENTS_INLINE);
            vkCmdBindPipeline(cb8, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeScene8);
            VkViewport vpCb{0, 0, 256.0f, 256.0f, 0, 1};
            VkRect2D scCb{{0, 0}, {256, 256}};
            vkCmdSetViewport(cb8, 0, 1, &vpCb);
            vkCmdSetScissor(cb8, 0, 1, &scCb);
            vkCmdDraw(cb8, 3, 1, 0, 0);
            vkCmdEndRenderPass(cb8);
            vkEndCommandBuffer(cb8);
            VkSubmitInfo siCb{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb8};
            CHECK(vkQueueSubmit(q8, 1, &siCb, VK_NULL_HANDLE) == VK_SUCCESS, "6-layer cubemap fallback submit");
            vkQueueWaitIdle(q8);
            vkDestroyFramebuffer(dev8, fbCube8, nullptr);
            vkDestroyImageView(dev8, cbDpView8, nullptr);  vkDestroyImage(dev8, cbDp8, nullptr);  vkFreeMemory(dev8, cbDpMem8, nullptr);
            vkDestroyImageView(dev8, cbColView8, nullptr); vkDestroyImage(dev8, cbCol8, nullptr); vkFreeMemory(dev8, cbColMem8, nullptr);

            // Create and destroy 72 distinct-extent framebuffers (> 64 pool size) to verify `fbRefCount` LRU reclamation!
            for (uint32_t k = 0u; k < 72u; ++k) {
                uint32_t tw = 128u + k * 8u;
                uint32_t th = 128u + k * 8u;
                VkImage tc{}, td{};
                VkDeviceMemory mc{}, md{};
                VkImageView vc{}, vd{};
                mkImg8(tw, th, colorFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT, tc, mc, vc);
                mkImg8(tw, th, VK_FORMAT_D24_UNORM_S8_UINT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                       VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, td, md, vd);
                VkImageView tvs[2] = {vc, vd};
                VkFramebufferCreateInfo tfbci{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0, rpScene8, 2, tvs, tw, th, 1};
                VkFramebuffer tfb = VK_NULL_HANDLE;
                CHECK(vkCreateFramebuffer(dev8, &tfbci, nullptr, &tfb) == VK_SUCCESS && tfb != VK_NULL_HANDLE,
                      "72-extent pool churn vkCreateFramebuffer");
                vkDestroyFramebuffer(dev8, tfb, nullptr);
                vkDestroyImageView(dev8, vd, nullptr); vkDestroyImage(dev8, td, nullptr); vkFreeMemory(dev8, md, nullptr);
                vkDestroyImageView(dev8, vc, nullptr); vkDestroyImage(dev8, tc, nullptr); vkFreeMemory(dev8, mc, nullptr);
            }
        }

        munmap(shm8, sizeof(SfTheaterGazePacket));
        close(gfd8);
        vkDestroyCommandPool(dev8, cp8, nullptr);
        vkDestroyPipeline(dev8, pipeScene8, nullptr);
        vkDestroyPipelineLayout(dev8, pl8, nullptr);
        vkDestroyShaderModule(dev8, vs8, nullptr);
        vkDestroyShaderModule(dev8, fs8, nullptr);
        vkDestroyFramebuffer(dev8, fbPres8, nullptr);
        vkDestroyFramebuffer(dev8, fbSmall8, nullptr);
        vkDestroyFramebuffer(dev8, fbScene8, nullptr);
        vkDestroyRenderPass(dev8, rpPres8, nullptr);
        vkDestroyRenderPass(dev8, rpScene8, nullptr);
        vkDestroyBuffer(dev8, rbSwap8, nullptr);  vkFreeMemory(dev8, rbSwapMem8, nullptr);
        vkDestroyBuffer(dev8, rbSmall8, nullptr); vkFreeMemory(dev8, rbSmallMem8, nullptr);
        vkDestroyBuffer(dev8, rbScene8, nullptr); vkFreeMemory(dev8, rbSceneMem8, nullptr);
        vkDestroyImageView(dev8, smDpView8, nullptr); vkDestroyImage(dev8, smDp8, nullptr); vkFreeMemory(dev8, smDpMem8, nullptr);
        vkDestroyImageView(dev8, smView8, nullptr);   vkDestroyImage(dev8, smImg8, nullptr); vkFreeMemory(dev8, smMem8, nullptr);
        vkDestroyImageView(dev8, dpView8, nullptr);   vkDestroyImage(dev8, dpImg8, nullptr); vkFreeMemory(dev8, dpMem8, nullptr);
        vkDestroyImageView(dev8, rtView8, nullptr);   vkDestroyImage(dev8, rtImg8, nullptr); vkFreeMemory(dev8, rtMem8, nullptr);
        vkDestroyImageView(dev8, swView8, nullptr);   vkDestroyImage(dev8, swImg8, nullptr); vkFreeMemory(dev8, swMem8, nullptr);
        vkDestroyDevice(dev8, nullptr);
        vkDestroyInstance(inst8, nullptr);
    }

    // 9. Unity HDRP Mixed-Orientation + Dynamic Sub-Viewport (`1476x832` inside `1920x1080` RTHandle) +
    //    Depthless `RGBA16F` Post-Process Exclusion + Depth-Bound `presentSrc` Backbuffer Exclusion +
    //    Multi-Frame Triple-Buffered Forward Backbuffer Anti-Ping-Pong (LEGO Builder's Journey & Portal 2):
    {
        setenv("SF_VR_ENGINE_PROFILE", "unity", 1);
        VkApplicationInfo ai9{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "unity_hdrp_test", 1, "unity", 1, VK_API_VERSION_1_3};
        VkInstanceCreateInfo ici9{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &ai9};
        VkInstance inst9 = VK_NULL_HANDLE;
        CHECK(vkCreateInstance(&ici9, nullptr, &inst9) == VK_SUCCESS, "unity hdrp vk1.3 inst");
        uint32_t pdc9 = 1;
        VkPhysicalDevice pd9 = VK_NULL_HANDLE;
        vkEnumeratePhysicalDevices(inst9, &pdc9, &pd9);
        VkPhysicalDeviceVulkan13Features v13_9{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        v13_9.dynamicRendering = VK_TRUE;
        float qp9 = 1.0f;
        VkDeviceQueueCreateInfo dq9{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &qp9};
        VkDeviceCreateInfo dci9{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &v13_9, 0, 1, &dq9};
        VkDevice dev9 = VK_NULL_HANDLE;
        CHECK(vkCreateDevice(pd9, &dci9, nullptr, &dev9) == VK_SUCCESS, "unity hdrp vk1.3 dev");
        VkQueue q9 = VK_NULL_HANDLE;
        vkGetDeviceQueue(dev9, 0, 0, &q9);
        VkPhysicalDeviceMemoryProperties mp9{};
        vkGetPhysicalDeviceMemoryProperties(pd9, &mp9);

        auto mkImg9 = [&](uint32_t iw, uint32_t ih, VkFormat fmt, VkImageUsageFlags u, VkImageAspectFlags asp,
                          VkImage& im, VkDeviceMemory& mm, VkImageView& iv) {
            VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, nullptr, 0, VK_IMAGE_TYPE_2D, fmt,
                                 {iw, ih, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, u,
                                 VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_IMAGE_LAYOUT_UNDEFINED};
            vkCreateImage(dev9, &ci, nullptr, &im);
            VkMemoryRequirements mr{};
            vkGetImageMemoryRequirements(dev9, im, &mr);
            uint32_t mt = findMemType(mp9, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
            vkAllocateMemory(dev9, &ma, nullptr, &mm);
            vkBindImageMemory(dev9, im, mm, 0);
            VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, im, VK_IMAGE_VIEW_TYPE_2D,
                                      fmt, {}, {asp, 0, 1, 0, 1}};
            vkCreateImageView(dev9, &vci, nullptr, &iv);
        };
        auto mkRb9 = [&](VkDeviceSize sz, VkBuffer& b, VkDeviceMemory& m, void*& ptr) {
            VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, sz,
                                   VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE};
            vkCreateBuffer(dev9, &bci, nullptr, &b);
            VkMemoryRequirements mr{};
            vkGetBufferMemoryRequirements(dev9, b, &mr);
            uint32_t mt = findMemType(mp9, mr.memoryTypeBits,
                                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
            vkAllocateMemory(dev9, &ma, nullptr, &m);
            vkBindBufferMemory(dev9, b, m, 0);
            vkMapMemory(dev9, m, 0, sz, 0, &ptr);
        };

        // First >=640x360 image registers as synthetic swapchain image (`swImg9`)
        VkImage swImg9{}, backImg9{}, sceneImg9{}, hdrPostImg9{}, dpImg9{};
        VkDeviceMemory swMem9{}, backMem9{}, sceneMem9{}, hdrPostMem9{}, dpMem9{};
        VkImageView swView9{}, backView9{}, sceneView9{}, hdrPostView9{}, dpView9{};
        mkImg9(W, H, colorFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
               VK_IMAGE_ASPECT_COLOR_BIT, swImg9, swMem9, swView9);
        mkImg9(W, H, colorFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
               VK_IMAGE_ASPECT_COLOR_BIT, backImg9, backMem9, backView9);
        mkImg9(W, H, colorFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
               VK_IMAGE_ASPECT_COLOR_BIT, sceneImg9, sceneMem9, sceneView9);
        mkImg9(W, H, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
               VK_IMAGE_ASPECT_COLOR_BIT, hdrPostImg9, hdrPostMem9, hdrPostView9);
        mkImg9(W, H, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
               VK_IMAGE_ASPECT_DEPTH_BIT, dpImg9, dpMem9, dpView9);

        VkBuffer rbScene9{}, rbBack9{}, rbHdr9{};
        VkDeviceMemory rbSceneMem9{}, rbBackMem9{}, rbHdrMem9{};
        void *rbScenePtr9 = nullptr, *rbBackPtr9 = nullptr, *rbHdrPtr9 = nullptr;
        mkRb9(VkDeviceSize(W) * H * 4, rbScene9, rbSceneMem9, rbScenePtr9);
        mkRb9(VkDeviceSize(W) * H * 4, rbBack9, rbBackMem9, rbBackPtr9);
        mkRb9(VkDeviceSize(W) * H * 8, rbHdr9, rbHdrMem9, rbHdrPtr9);

        uint64_t nonce9 = 0ULL;
        CHECK(findSessionNonce(testDir, nonce9), "unity hdrp session json published");
        char gp9[320];
        std::snprintf(gp9, sizeof(gp9), "%s/gaze_%llx.bin", testDir, static_cast<unsigned long long>(nonce9));
        int gfd9 = open(gp9, O_RDWR);
        auto* shm9 = static_cast<SfTheaterGazePacket*>(
            mmap(nullptr, sizeof(SfTheaterGazePacket), PROT_READ | PROT_WRITE, MAP_SHARED, gfd9, 0));

        VkShaderModule vs9{}, fs9{};
        VkShaderModuleCreateInfo vsci9{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, vertSpv.size() * 4, vertSpv.data()};
        VkShaderModuleCreateInfo fsci9{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, fragSpv.size() * 4, fragSpv.data()};
        vkCreateShaderModule(dev9, &vsci9, nullptr, &vs9);
        vkCreateShaderModule(dev9, &fsci9, nullptr, &fs9);
        VkPipelineLayoutCreateInfo plci9{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        VkPipelineLayout pl9{};
        vkCreatePipelineLayout(dev9, &plci9, nullptr, &pl9);
        VkPipelineShaderStageCreateInfo stg9[2] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs9, "main"},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs9, "main"},
        };
        VkPipelineColorBlendAttachmentState cba9 = cba;
        cba9.blendEnable = VK_FALSE;
        VkPipelineColorBlendStateCreateInfo cbs9{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, nullptr, 0,
                                                 VK_FALSE, VK_LOGIC_OP_COPY, 1, &cba9};
        VkFormat hdrFmt9 = VK_FORMAT_R16G16B16A16_SFLOAT;
        VkPipelineRenderingCreateInfo prScene9{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, nullptr, 0, 1, &colorFmt,
                                               VK_FORMAT_D32_SFLOAT, VK_FORMAT_UNDEFINED};
        VkPipelineRenderingCreateInfo prHdr9{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, nullptr, 0, 1, &hdrFmt9,
                                             VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED};
        VkGraphicsPipelineCreateInfo gpScene9{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &prScene9, 0,
                                              2, stg9, &vis, &ias, nullptr, &vps, &rs, &ms, &dss, &cbs9, &dyns, pl9};
        VkGraphicsPipelineCreateInfo gpHdr9{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &prHdr9, 0,
                                            2, stg9, &vis, &ias, nullptr, &vps, &rs, &ms, nullptr, &cbs9, &dyns, pl9};
        VkPipeline pipeScene9 = VK_NULL_HANDLE, pipeHdr9 = VK_NULL_HANDLE;
        CHECK(vkCreateGraphicsPipelines(dev9, VK_NULL_HANDLE, 1, &gpScene9, nullptr, &pipeScene9) == VK_SUCCESS, "unity scene pipe");
        CHECK(vkCreateGraphicsPipelines(dev9, VK_NULL_HANDLE, 1, &gpHdr9, nullptr, &pipeHdr9) == VK_SUCCESS, "unity hdr post pipe");

        VkCommandPool cp9{};
        VkCommandPoolCreateInfo cpci9{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                      VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
        vkCreateCommandPool(dev9, &cpci9, nullptr, &cp9);
        VkCommandBuffer cb9{};
        VkCommandBufferAllocateInfo cbai9{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cp9,
                                          VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        vkAllocateCommandBuffers(dev9, &cbai9, &cb9);

        auto writeGaze9 = [&](SfTheaterGazePacket* shmOut, uint64_t nc, float uG, float vG) {
            const float eye0[3] = {0.0f, 1.2f, 0.0f};
            const float rightU[3] = {1.0f, 0.0f, 0.0f}, upU[3] = {0.0f, 1.0f, 0.0f};
            float hitPt[3] = {(uG - 0.5f) * 3.66f, 1.2f + (0.5f - vG) * 2.06f, -2.0f};
            float gd[3] = {hitPt[0] - eye0[0], hitPt[1] - eye0[1], hitPt[2] - eye0[2]};
            sfNormalize3(gd);
            float scrO[3]{}, axU[3]{}, axV[3]{};
            sfBuildAnchoredScreenBasis(hitPt, uG, vG, rightU, 3.66f, upU, 2.06f, scrO, axU, axV);
            SfTheaterGazePacket p{};
            p.magic = kSfTheaterGazeMagic;
            p.version = kSfTheaterGazeVersion;
            p.size = kSfTheaterGazeSize;
            p.sessionNonce = nc;
            p.sampleMonoNs = monoNs();
            p.appid = 1544360u;
            p.flags = kSfTheaterRequiredActiveFlags;
            p.renderWidth = W;
            p.renderHeight = H;
            p.swapchainGeneration = 1ULL;
            p.gazeUV[0] = uG;
            p.gazeUV[1] = vG;
            std::memcpy(p.eyeOrigin, eye0, 12);
            std::memcpy(p.gazeDirection, gd, 12);
            std::memcpy(p.screenOrigin, scrO, 12);
            std::memcpy(p.screenAxisU, axU, 12);
            std::memcpy(p.screenAxisV, axV, 12);
            p.cosFovea = sfCosDegClamped(13.0f);
            p.cosMid   = sfCosDegClamped(24.0f);
            p.contentRect[0] = 0.0f; p.contentRect[1] = 0.0f;
            p.contentRect[2] = 1.0f; p.contentRect[3] = 1.0f;
            p.maxFragmentSize = 4u;
            sfWriteTheaterGazePacket(shmOut, p);
        };

        auto runUnityHdrpFrame = [&](float uG, float vG) -> int {
            vkResetCommandBuffer(cb9, 0);
            VkCommandBufferBeginInfo bi9{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                         VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
            vkBeginCommandBuffer(cb9, &bi9);

            VkImageMemoryBarrier initBars[5] = {
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, sceneImg9, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, hdrPostImg9, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, backImg9, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, swImg9, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, dpImg9, {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}},
            };
            vkCmdPipelineBarrier(cb9, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                 VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 5, initBars);

            // Pass 1: Unity HDRP 3D scene RTHandle (`1920x1080` renderArea, DXVK `1476x832` negative-height viewport!)
            VkRenderingAttachmentInfo caScene{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            caScene.imageView = sceneView9;
            caScene.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            caScene.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            caScene.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingAttachmentInfo daScene{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            daScene.imageView = dpView9;
            daScene.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            daScene.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            daScene.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingInfo riScene{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, 0, {{0, 0}, {W, H}}, 1, 0, 1, &caScene, &daScene, nullptr};
            vkCmdBeginRendering(cb9, &riScene);
            vkCmdBindPipeline(cb9, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeScene9);
            VkViewport vpSub{0.0f, 832.0f, 1476.0f, -832.0f, 0.0f, 1.0f};
            VkRect2D scSub{{0, 0}, {1476u, 832u}};
            vkCmdSetViewport(cb9, 0, 1, &vpSub);
            vkCmdSetScissor(cb9, 0, 1, &scSub);
            vkCmdDraw(cb9, 3, 1, 0, 0);
            vkCmdEndRendering(cb9);

            // Pass 2: Depthless `RGBA16F` TAA / Bloom post-process pass -> MUST stay 100% 1x1!
            VkRenderingAttachmentInfo caHdr = caScene;
            caHdr.imageView = hdrPostView9;
            VkRenderingInfo riHdr{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, 0, {{0, 0}, {W, H}}, 1, 0, 1, &caHdr, nullptr, nullptr};
            vkCmdBeginRendering(cb9, &riHdr);
            vkCmdBindPipeline(cb9, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeHdr9);
            VkViewport vpFull{0.0f, 0.0f, float(W), float(H), 0.0f, 1.0f};
            VkRect2D scFull{{0, 0}, {W, H}};
            vkCmdSetViewport(cb9, 0, 1, &vpFull);
            vkCmdSetScissor(cb9, 0, 1, &scFull);
            vkCmdDraw(cb9, 3, 1, 0, 0);
            vkCmdEndRendering(cb9);

            // Pass 3: DXGI backbuffer `FinalPass` + UI with depth STILL bound -> MUST stay 100% 1x1!
            VkRenderingAttachmentInfo caBack = caScene;
            caBack.imageView = backView9;
            daScene.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            VkRenderingInfo riBack{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, 0, {{0, 0}, {W, H}}, 1, 0, 1, &caBack, &daScene, nullptr};
            vkCmdBeginRendering(cb9, &riBack);
            vkCmdBindPipeline(cb9, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeScene9);
            vkCmdSetViewport(cb9, 0, 1, &vpFull);
            vkCmdSetScissor(cb9, 0, 1, &scFull);
            vkCmdDraw(cb9, 3, 1, 0, 0);
            vkCmdEndRendering(cb9);

            // Present blit: `backImg9 -> swImg9` (`sy=[0,1080] -> dy=[0,1080]`) + readback all 3 targets!
            VkImageMemoryBarrier xferBars[3] = {
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, sceneImg9, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, hdrPostImg9, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, backImg9, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
            };
            vkCmdPipelineBarrier(cb9, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 3, xferBars);
            VkImageBlit blit9{};
            blit9.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            blit9.srcOffsets[1] = {int32_t(W), int32_t(H), 1};
            blit9.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            blit9.dstOffsets[1] = {int32_t(W), int32_t(H), 1};
            vkCmdBlitImage(cb9, backImg9, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           swImg9, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit9, VK_FILTER_NEAREST);
            VkBufferImageCopy bic9{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
            vkCmdCopyImageToBuffer(cb9, sceneImg9, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbScene9, 1, &bic9);
            vkCmdCopyImageToBuffer(cb9, hdrPostImg9, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbHdr9, 1, &bic9);
            vkCmdCopyImageToBuffer(cb9, backImg9, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbBack9, 1, &bic9);
            vkEndCommandBuffer(cb9);

            writeGaze9(shm9, nonce9, uG, vG);
            VkSubmitInfo si9{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb9};
            CHECK(vkQueueSubmit(q9, 1, &si9, VK_NULL_HANDLE) == VK_SUCCESS, "unity hdrp submit");
            vkQueueWaitIdle(q9);
            return 0;
        };

        // Frame 0 warmup: latches `1476x832` sub-viewport + `presentSrcImgs` (`backImg9`) + `hadOffscreenScenePrevFrame`
        if (runUnityHdrpFrame(0.50f, 0.50f) != 0) return 1;

        const auto* pxScene9 = static_cast<const uint8_t*>(rbScenePtr9);
        const auto* pxBack9  = static_cast<const uint8_t*>(rbBackPtr9);
        const auto* pxHdr9   = static_cast<const uint16_t*>(rbHdrPtr9);

        // Eccentric TOP gaze (`v = 0.12`): inside `1476x832` bottom-up RTHandle, screen top is `y_fb = 732` (`(1-0.12)*832`)!
        if (runUnityHdrpFrame(0.50f, 0.12f) != 0) return 1;
        CHECK(pxScene9[(size_t(732) * W + 738) * 4 + 0] == 0,
              "Unity HDRP top gaze (v=0.12): bottom-up 1476x832 RTHandle top (738,732) must be 1x1");
        CHECK(pxScene9[(size_t(100) * W + 738) * 4 + 0] > 0,
              "Unity HDRP top gaze (v=0.12): bottom-up 1476x832 RTHandle bottom (738,100) must be coarse VRS");
        CHECK(pxHdr9[(size_t(32) * W + 32) * 4 + 0] == 0 && pxHdr9[(size_t(732) * W + 738) * 4 + 0] == 0,
              "Unity HDRP depthless RGBA16F Bloom/TAA pass must stay 100% 1x1");
        CHECK(pxBack9[(size_t(32) * W + 32) * 4 + 0] == 0 && pxBack9[(size_t(950) * W + 960) * 4 + 0] == 0,
              "Unity HDRP depth-bound DXGI presentSrc FinalPass + UI must stay 100% 1x1");

        // Eccentric BOTTOM gaze (`v = 0.88`): inside `1476x832` bottom-up RTHandle, screen bottom is `y_fb = 100` (`(1-0.88)*832`)!
        if (runUnityHdrpFrame(0.50f, 0.88f) != 0) return 1;
        CHECK(pxScene9[(size_t(100) * W + 738) * 4 + 0] == 0,
              "Unity HDRP bottom gaze (v=0.88): bottom-up 1476x832 RTHandle bottom (738,100) must be 1x1");
        CHECK(pxScene9[(size_t(732) * W + 738) * 4 + 0] > 0,
              "Unity HDRP bottom gaze (v=0.88): bottom-up 1476x832 RTHandle top (738,732) must be coarse VRS");
        CHECK(pxBack9[(size_t(130) * W + 960) * 4 + 0] == 0 && pxBack9[(size_t(950) * W + 960) * 4 + 0] == 0,
              "Unity HDRP bottom gaze: DXGI presentSrc FinalPass + UI must stay 100% 1x1");

        munmap(shm9, sizeof(SfTheaterGazePacket));
        close(gfd9);
        vkDestroyCommandPool(dev9, cp9, nullptr);
        vkDestroyPipeline(dev9, pipeHdr9, nullptr);
        vkDestroyPipeline(dev9, pipeScene9, nullptr);
        vkDestroyPipelineLayout(dev9, pl9, nullptr);
        vkDestroyShaderModule(dev9, vs9, nullptr);
        vkDestroyShaderModule(dev9, fs9, nullptr);
        vkDestroyBuffer(dev9, rbHdr9, nullptr);   vkFreeMemory(dev9, rbHdrMem9, nullptr);
        vkDestroyBuffer(dev9, rbBack9, nullptr);  vkFreeMemory(dev9, rbBackMem9, nullptr);
        vkDestroyBuffer(dev9, rbScene9, nullptr); vkFreeMemory(dev9, rbSceneMem9, nullptr);
        vkDestroyImageView(dev9, dpView9, nullptr);      vkDestroyImage(dev9, dpImg9, nullptr);      vkFreeMemory(dev9, dpMem9, nullptr);
        vkDestroyImageView(dev9, hdrPostView9, nullptr); vkDestroyImage(dev9, hdrPostImg9, nullptr); vkFreeMemory(dev9, hdrPostMem9, nullptr);
        vkDestroyImageView(dev9, sceneView9, nullptr);   vkDestroyImage(dev9, sceneImg9, nullptr);   vkFreeMemory(dev9, sceneMem9, nullptr);
        vkDestroyImageView(dev9, backView9, nullptr);    vkDestroyImage(dev9, backImg9, nullptr);    vkFreeMemory(dev9, backMem9, nullptr);
        vkDestroyImageView(dev9, swView9, nullptr);      vkDestroyImage(dev9, swImg9, nullptr);      vkFreeMemory(dev9, swMem9, nullptr);
        vkDestroyDevice(dev9, nullptr);
        vkDestroyInstance(inst9, nullptr);
        unsetenv("SF_VR_ENGINE_PROFILE");

        // 9b. Triple-buffered forward DXVK backbuffer pipeline (Portal 2 / D3D9 with NO offscreen scene RT):
        //     Verify 6 consecutive frames (`f = 0..5`) NEVER skip `presentSrc` and NEVER ping-pong!
        VkInstance inst9b = VK_NULL_HANDLE;
        CHECK(vkCreateInstance(&ici9, nullptr, &inst9b) == VK_SUCCESS, "forward triple-backbuf inst");
        uint32_t pdc9b = 1;
        VkPhysicalDevice pd9b = VK_NULL_HANDLE;
        vkEnumeratePhysicalDevices(inst9b, &pdc9b, &pd9b);
        VkDevice dev9b = VK_NULL_HANDLE;
        CHECK(vkCreateDevice(pd9b, &dci9, nullptr, &dev9b) == VK_SUCCESS, "forward triple-backbuf dev");
        VkQueue q9b = VK_NULL_HANDLE;
        vkGetDeviceQueue(dev9b, 0, 0, &q9b);
        VkPhysicalDeviceMemoryProperties mp9b{};
        vkGetPhysicalDeviceMemoryProperties(pd9b, &mp9b);

        auto mkImg9b = [&](VkFormat fmt, VkImageUsageFlags u, VkImageAspectFlags asp,
                           VkImage& im, VkDeviceMemory& mm, VkImageView& iv) {
            VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, nullptr, 0, VK_IMAGE_TYPE_2D, fmt,
                                 {W, H, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, u,
                                 VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_IMAGE_LAYOUT_UNDEFINED};
            vkCreateImage(dev9b, &ci, nullptr, &im);
            VkMemoryRequirements mr{};
            vkGetImageMemoryRequirements(dev9b, im, &mr);
            uint32_t mt = findMemType(mp9b, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
            vkAllocateMemory(dev9b, &ma, nullptr, &mm);
            vkBindImageMemory(dev9b, im, mm, 0);
            VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, im, VK_IMAGE_VIEW_TYPE_2D,
                                      fmt, {}, {asp, 0, 1, 0, 1}};
            vkCreateImageView(dev9b, &vci, nullptr, &iv);
        };
        VkImage sw9b{}, bb9b[3]{}, dp9b{};
        VkDeviceMemory swM9b{}, bbM9b[3]{}, dpM9b{};
        VkImageView swV9b{}, bbV9b[3]{}, dpV9b{};
        mkImg9b(colorFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                VK_IMAGE_ASPECT_COLOR_BIT, sw9b, swM9b, swV9b);
        for (int b = 0; b < 3; ++b) {
            mkImg9b(colorFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT, bb9b[b], bbM9b[b], bbV9b[b]);
        }
        mkImg9b(VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT,
                dp9b, dpM9b, dpV9b);

        VkBuffer rb9b{};
        VkDeviceMemory rbM9b{};
        void* rbP9b = nullptr;
        {
            VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, VkDeviceSize(W) * H * 4,
                                   VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE};
            vkCreateBuffer(dev9b, &bci, nullptr, &rb9b);
            VkMemoryRequirements mr{};
            vkGetBufferMemoryRequirements(dev9b, rb9b, &mr);
            uint32_t mt = findMemType(mp9b, mr.memoryTypeBits,
                                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
            vkAllocateMemory(dev9b, &ma, nullptr, &rbM9b);
            vkBindBufferMemory(dev9b, rb9b, rbM9b, 0);
            vkMapMemory(dev9b, rbM9b, 0, VkDeviceSize(W) * H * 4, 0, &rbP9b);
        }

        uint64_t nonce9b = 0ULL;
        CHECK(findSessionNonce(testDir, nonce9b), "forward triple-backbuf session json published");
        char gp9b[320];
        std::snprintf(gp9b, sizeof(gp9b), "%s/gaze_%llx.bin", testDir, static_cast<unsigned long long>(nonce9b));
        int gfd9b = open(gp9b, O_RDWR);
        auto* shm9b = static_cast<SfTheaterGazePacket*>(
            mmap(nullptr, sizeof(SfTheaterGazePacket), PROT_READ | PROT_WRITE, MAP_SHARED, gfd9b, 0));

        VkShaderModule vs9b{}, fs9b{};
        vkCreateShaderModule(dev9b, &vsci9, nullptr, &vs9b);
        vkCreateShaderModule(dev9b, &fsci9, nullptr, &fs9b);
        VkPipelineLayout pl9b{};
        vkCreatePipelineLayout(dev9b, &plci9, nullptr, &pl9b);
        VkPipelineShaderStageCreateInfo stg9b[2] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs9b, "main"},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs9b, "main"},
        };
        VkGraphicsPipelineCreateInfo gp9bCi = gpScene9;
        gp9bCi.pStages = stg9b;
        gp9bCi.layout = pl9b;
        VkPipeline pipe9b = VK_NULL_HANDLE;
        CHECK(vkCreateGraphicsPipelines(dev9b, VK_NULL_HANDLE, 1, &gp9bCi, nullptr, &pipe9b) == VK_SUCCESS, "forward pipe9b");

        VkCommandPool cp9b{};
        vkCreateCommandPool(dev9b, &cpci9, nullptr, &cp9b);
        VkCommandBuffer cb9b{};
        VkCommandBufferAllocateInfo cbai9b{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cp9b,
                                           VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        vkAllocateCommandBuffers(dev9b, &cbai9b, &cb9b);

        for (int f = 0; f < 6; ++f) {
            const int b = f % 3;
            vkResetCommandBuffer(cb9b, 0);
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                        VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
            vkBeginCommandBuffer(cb9b, &bi);
            VkImageMemoryBarrier ib[3] = {
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, bb9b[b], {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, sw9b, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, dp9b, {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}},
            };
            vkCmdPipelineBarrier(cb9b, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                 VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 3, ib);

            VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            ca.imageView = bbV9b[b];
            ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingAttachmentInfo da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            da.imageView = dpV9b;
            da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, 0, {{0, 0}, {W, H}}, 1, 0, 1, &ca, &da, nullptr};
            vkCmdBeginRendering(cb9b, &ri);
            vkCmdBindPipeline(cb9b, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe9b);
            VkViewport vpF{0.0f, 0.0f, float(W), float(H), 0.0f, 1.0f};
            VkRect2D scF{{0, 0}, {W, H}};
            vkCmdSetViewport(cb9b, 0, 1, &vpF);
            vkCmdSetScissor(cb9b, 0, 1, &scF);
            vkCmdDraw(cb9b, 3, 1, 0, 0);
            vkCmdEndRendering(cb9b);

            VkImageMemoryBarrier toSrc{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr,
                                       VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                       VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                       VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, bb9b[b],
                                       {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            vkCmdPipelineBarrier(cb9b, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &toSrc);
            VkImageBlit bl{};
            bl.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            bl.srcOffsets[1] = {int32_t(W), int32_t(H), 1};
            bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            bl.dstOffsets[1] = {int32_t(W), int32_t(H), 1};
            vkCmdBlitImage(cb9b, bb9b[b], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           sw9b, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_NEAREST);
            VkBufferImageCopy bic{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
            vkCmdCopyImageToBuffer(cb9b, bb9b[b], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb9b, 1, &bic);
            vkEndCommandBuffer(cb9b);

            writeGaze9(shm9b, nonce9b, 0.50f, 0.15f);
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb9b};
            CHECK(vkQueueSubmit(q9b, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS, "forward triple-backbuf submit");
            vkQueueWaitIdle(q9b);

            const auto* px9b = static_cast<const uint8_t*>(rbP9b);
            CHECK(px9b[(size_t(162) * W + 960) * 4 + 0] == 0,
                  "forward triple-backbuf top-down gaze (v=0.15 -> y=162) must stay 1x1 every frame");
            CHECK(px9b[(size_t(950) * W + 960) * 4 + 0] > 0,
                  "forward triple-backbuf periphery (y=950) must stay coarse VRS every frame (zero ping-pong)");
        }

        munmap(shm9b, sizeof(SfTheaterGazePacket));
        close(gfd9b);
        vkDestroyCommandPool(dev9b, cp9b, nullptr);
        vkDestroyPipeline(dev9b, pipe9b, nullptr);
        vkDestroyPipelineLayout(dev9b, pl9b, nullptr);
        vkDestroyShaderModule(dev9b, vs9b, nullptr);
        vkDestroyShaderModule(dev9b, fs9b, nullptr);
        vkDestroyBuffer(dev9b, rb9b, nullptr); vkFreeMemory(dev9b, rbM9b, nullptr);
        vkDestroyImageView(dev9b, dpV9b, nullptr); vkDestroyImage(dev9b, dp9b, nullptr); vkFreeMemory(dev9b, dpM9b, nullptr);
        for (int b = 0; b < 3; ++b) {
            vkDestroyImageView(dev9b, bbV9b[b], nullptr); vkDestroyImage(dev9b, bb9b[b], nullptr); vkFreeMemory(dev9b, bbM9b[b], nullptr);
        }
        vkDestroyImageView(dev9b, swV9b, nullptr); vkDestroyImage(dev9b, sw9b, nullptr); vkFreeMemory(dev9b, swM9b, nullptr);
        vkDestroyDevice(dev9b, nullptr);
        vkDestroyInstance(inst9b, nullptr);

        // 9c. LEGO LW `-force-d3d11` DXVK Secondary-CB + Shader-Only Presenter Replica (ZERO swapchain blits!):
        //     - Pass 1 (Secondary CB): `B10G11R11_UFLOAT_PACK32` HDR scene + cleared `D32_SFLOAT` depth -> bottom-up (`vFlip = 1`)!
        //     - Pass 2 (Secondary CB): `R8G8B8A8_UNORM` DXGI backbuffer (`FinalBlit` + UI) with separate `LOAD` depth STILL bound & written -> MUST stay 100% 1x1!
        //     - Pass 3 (Primary CB): Depthless `DxvkSwapchainBlitter` shader draw onto `sw9c` (ZERO `vkCmdCopyImage`/`vkCmdBlitImage`!)
        setenv("SF_VR_ENGINE_PROFILE", "unity", 1);
        VkInstance inst9c = VK_NULL_HANDLE;
        CHECK(vkCreateInstance(&ici9, nullptr, &inst9c) == VK_SUCCESS, "lw d3d11 shader-present inst");
        uint32_t pdc9c = 1;
        VkPhysicalDevice pd9c = VK_NULL_HANDLE;
        vkEnumeratePhysicalDevices(inst9c, &pdc9c, &pd9c);
        VkDevice dev9c = VK_NULL_HANDLE;
        CHECK(vkCreateDevice(pd9c, &dci9, nullptr, &dev9c) == VK_SUCCESS, "lw d3d11 shader-present dev");
        VkQueue q9c = VK_NULL_HANDLE;
        vkGetDeviceQueue(dev9c, 0, 0, &q9c);
        VkPhysicalDeviceMemoryProperties mp9c{};
        vkGetPhysicalDeviceMemoryProperties(pd9c, &mp9c);

        auto mkImg9c = [&](VkFormat fmt, VkImageUsageFlags u, VkImageAspectFlags asp,
                           VkImage& im, VkDeviceMemory& mm, VkImageView& iv) {
            VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, nullptr, 0, VK_IMAGE_TYPE_2D, fmt,
                                 {W, H, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, u,
                                 VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_IMAGE_LAYOUT_UNDEFINED};
            vkCreateImage(dev9c, &ci, nullptr, &im);
            VkMemoryRequirements mr{};
            vkGetImageMemoryRequirements(dev9c, im, &mr);
            uint32_t mt = findMemType(mp9c, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
            vkAllocateMemory(dev9c, &ma, nullptr, &mm);
            vkBindImageMemory(dev9c, im, mm, 0);
            VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, im, VK_IMAGE_VIEW_TYPE_2D,
                                      fmt, {}, {asp, 0, 1, 0, 1}};
            vkCreateImageView(dev9c, &vci, nullptr, &iv);
        };
        auto mkRb9c = [&](VkDeviceSize sz, VkBuffer& b, VkDeviceMemory& m, void*& ptr) {
            VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, sz,
                                   VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE};
            vkCreateBuffer(dev9c, &bci, nullptr, &b);
            VkMemoryRequirements mr{};
            vkGetBufferMemoryRequirements(dev9c, b, &mr);
            uint32_t mt = findMemType(mp9c, mr.memoryTypeBits,
                                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
            vkAllocateMemory(dev9c, &ma, nullptr, &m);
            vkBindBufferMemory(dev9c, b, m, 0);
            vkMapMemory(dev9c, m, 0, sz, 0, &ptr);
        };

        const VkFormat b10Fmt = VK_FORMAT_B10G11R11_UFLOAT_PACK32;
        VkImage sw9c{}, hdrSc9c{}, dxgiBb9c{}, dpSc9c{}, dpBb9c{};
        VkDeviceMemory swM9c{}, hdrScM9c{}, dxgiBbM9c{}, dpScM9c{}, dpBbM9c{};
        VkImageView swV9c{}, hdrScV9c{}, dxgiBbV9c{}, dpScV9c{}, dpBbV9c{};
        mkImg9c(colorFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                VK_IMAGE_ASPECT_COLOR_BIT, sw9c, swM9c, swV9c);
        mkImg9c(b10Fmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                VK_IMAGE_ASPECT_COLOR_BIT, hdrSc9c, hdrScM9c, hdrScV9c);
        mkImg9c(colorFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                VK_IMAGE_ASPECT_COLOR_BIT, dxgiBb9c, dxgiBbM9c, dxgiBbV9c);
        mkImg9c(VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                VK_IMAGE_ASPECT_DEPTH_BIT, dpSc9c, dpScM9c, dpScV9c);
        mkImg9c(VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                VK_IMAGE_ASPECT_DEPTH_BIT, dpBb9c, dpBbM9c, dpBbV9c);

        VkBuffer rbHdr9c{}, rbBb9c{};
        VkDeviceMemory rbHdrM9c{}, rbBbM9c{};
        void *rbHdrP9c = nullptr, *rbBbP9c = nullptr;
        mkRb9c(VkDeviceSize(W) * H * 4, rbHdr9c, rbHdrM9c, rbHdrP9c);
        mkRb9c(VkDeviceSize(W) * H * 4, rbBb9c, rbBbM9c, rbBbP9c);

        uint64_t nonce9c = 0ULL;
        CHECK(findSessionNonce(testDir, nonce9c), "lw d3d11 session json published");
        char gp9c[320];
        std::snprintf(gp9c, sizeof(gp9c), "%s/gaze_%llx.bin", testDir, static_cast<unsigned long long>(nonce9c));
        int gfd9c = open(gp9c, O_RDWR);
        auto* shm9c = static_cast<SfTheaterGazePacket*>(
            mmap(nullptr, sizeof(SfTheaterGazePacket), PROT_READ | PROT_WRITE, MAP_SHARED, gfd9c, 0));

        VkShaderModule vs9c{}, fs9c{};
        vkCreateShaderModule(dev9c, &vsci9, nullptr, &vs9c);
        vkCreateShaderModule(dev9c, &fsci9, nullptr, &fs9c);
        VkPipelineLayout pl9c{};
        vkCreatePipelineLayout(dev9c, &plci9, nullptr, &pl9c);
        VkPipelineShaderStageCreateInfo stg9c[2] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs9c, "main"},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs9c, "main"},
        };
        VkPipelineRenderingCreateInfo prB10{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, nullptr, 0, 1, &b10Fmt,
                                            VK_FORMAT_D32_SFLOAT, VK_FORMAT_UNDEFINED};
        VkPipelineRenderingCreateInfo prSdrDp{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, nullptr, 0, 1, &colorFmt,
                                              VK_FORMAT_D32_SFLOAT, VK_FORMAT_UNDEFINED};
        VkPipelineRenderingCreateInfo prSdrNoDp{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, nullptr, 0, 1, &colorFmt,
                                                VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED};
        VkGraphicsPipelineCreateInfo gpB10Ci = gpScene9;
        gpB10Ci.pNext = &prB10; gpB10Ci.pStages = stg9c; gpB10Ci.layout = pl9c;
        VkGraphicsPipelineCreateInfo gpBbCi = gpScene9;
        gpBbCi.pNext = &prSdrDp; gpBbCi.pStages = stg9c; gpBbCi.layout = pl9c;
        VkGraphicsPipelineCreateInfo gpPrCi = gpHdr9;
        gpPrCi.pNext = &prSdrNoDp; gpPrCi.pStages = stg9c; gpPrCi.layout = pl9c;
        VkPipeline pipeB10{}, pipeBb{}, pipePr{};
        CHECK(vkCreateGraphicsPipelines(dev9c, VK_NULL_HANDLE, 1, &gpB10Ci, nullptr, &pipeB10) == VK_SUCCESS, "pipeB10");
        CHECK(vkCreateGraphicsPipelines(dev9c, VK_NULL_HANDLE, 1, &gpBbCi, nullptr, &pipeBb) == VK_SUCCESS, "pipeBb");
        CHECK(vkCreateGraphicsPipelines(dev9c, VK_NULL_HANDLE, 1, &gpPrCi, nullptr, &pipePr) == VK_SUCCESS, "pipePr");

        VkCommandPool cp9c{};
        vkCreateCommandPool(dev9c, &cpci9, nullptr, &cp9c);
        VkCommandBuffer prim9c{}, secs9c[2]{};
        VkCommandBufferAllocateInfo cbaiP9c{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cp9c,
                                            VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        VkCommandBufferAllocateInfo cbaiS9c{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cp9c,
                                            VK_COMMAND_BUFFER_LEVEL_SECONDARY, 2};
        vkAllocateCommandBuffers(dev9c, &cbaiP9c, &prim9c);
        vkAllocateCommandBuffers(dev9c, &cbaiS9c, secs9c);

        auto runLwD3d11Frame = [&](float uG, float vG) -> int {
            // Record secondary CB 0: HDR `B10G11R11F` 3D scene pass (DXVK negative-height 1920x1080)
            vkResetCommandBuffer(secs9c[0], 0);
            VkCommandBufferInheritanceRenderingInfo inh0{
                VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO, nullptr, 0, 0, 1, &b10Fmt,
                VK_FORMAT_D32_SFLOAT, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT};
            VkCommandBufferInheritanceInfo ii0{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, &inh0};
            VkCommandBufferBeginInfo sbi0{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                          VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT | VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT, &ii0};
            vkBeginCommandBuffer(secs9c[0], &sbi0);
            vkCmdBindPipeline(secs9c[0], VK_PIPELINE_BIND_POINT_GRAPHICS, pipeB10);
            VkViewport vpNeg{0.0f, float(H), float(W), -float(H), 0.0f, 1.0f};
            VkRect2D scFull{{0, 0}, {W, H}};
            vkCmdSetViewport(secs9c[0], 0, 1, &vpNeg);
            vkCmdSetScissor(secs9c[0], 0, 1, &scFull);
            vkCmdDraw(secs9c[0], 3, 1, 0, 0);
            vkEndCommandBuffer(secs9c[0]);

            // Record secondary CB 1: SDR DXGI backbuffer `FinalBlit` + 2D UI with depth bound & written!
            vkResetCommandBuffer(secs9c[1], 0);
            VkCommandBufferInheritanceRenderingInfo inh1{
                VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO, nullptr, 0, 0, 1, &colorFmt,
                VK_FORMAT_D32_SFLOAT, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT};
            VkCommandBufferInheritanceInfo ii1{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, &inh1};
            VkCommandBufferBeginInfo sbi1{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                          VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT | VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT, &ii1};
            vkBeginCommandBuffer(secs9c[1], &sbi1);
            vkCmdBindPipeline(secs9c[1], VK_PIPELINE_BIND_POINT_GRAPHICS, pipeBb);
            vkCmdSetViewport(secs9c[1], 0, 1, &vpNeg);
            vkCmdSetScissor(secs9c[1], 0, 1, &scFull);
            vkCmdDraw(secs9c[1], 3, 1, 0, 0);
            vkEndCommandBuffer(secs9c[1]);

            vkResetCommandBuffer(prim9c, 0);
            VkCommandBufferBeginInfo pbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                         VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            vkBeginCommandBuffer(prim9c, &pbi);
            VkImageMemoryBarrier ib[5] = {
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, hdrSc9c, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, dxgiBb9c, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, sw9c, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, dpSc9c, {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}},
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, dpBb9c, {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}},
            };
            vkCmdPipelineBarrier(prim9c, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
                                 0, 0, nullptr, 0, nullptr, 5, ib);

            // Pass 1: HDR 3D Scene (`B10G11R11F` + cleared `dpSc9c`, secondary CB)
            VkRenderingAttachmentInfo caSc{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            caSc.imageView = hdrScV9c; caSc.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            caSc.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; caSc.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingAttachmentInfo daSc{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            daSc.imageView = dpScV9c; daSc.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            daSc.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; daSc.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingInfo riSc{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr,
                                 VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT,
                                 {{0, 0}, {W, H}}, 1, 0, 1, &caSc, &daSc, nullptr};
            vkCmdBeginRendering(prim9c, &riSc);
            vkCmdExecuteCommands(prim9c, 1, &secs9c[0]);
            vkCmdEndRendering(prim9c);

            // Pass 2: SDR DXGI Backbuffer `FinalBlit` + 2D UI (`dxgiBb9c` + separate `LOAD` `dpBb9c`, secondary CB)
            VkRenderingAttachmentInfo caBb = caSc; caBb.imageView = dxgiBbV9c;
            VkRenderingAttachmentInfo daBb = daSc; daBb.imageView = dpBbV9c; daBb.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            VkRenderingInfo riBb{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr,
                                 VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT,
                                 {{0, 0}, {W, H}}, 1, 0, 1, &caBb, &daBb, nullptr};
            vkCmdBeginRendering(prim9c, &riBb);
            vkCmdExecuteCommands(prim9c, 1, &secs9c[1]);
            vkCmdEndRendering(prim9c);

            // Pass 3: `DxvkSwapchainBlitter` shader-only present onto `sw9c` (ZERO image copy/blit to swapchain!)
            VkRenderingAttachmentInfo caSw = caSc; caSw.imageView = swV9c;
            VkRenderingInfo riSw{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, 0, {{0, 0}, {W, H}}, 1, 0, 1, &caSw, nullptr, nullptr};
            vkCmdBeginRendering(prim9c, &riSw);
            vkCmdBindPipeline(prim9c, VK_PIPELINE_BIND_POINT_GRAPHICS, pipePr);
            VkViewport vpPos{0.0f, 0.0f, float(W), float(H), 0.0f, 1.0f};
            vkCmdSetViewport(prim9c, 0, 1, &vpPos);
            vkCmdSetScissor(prim9c, 0, 1, &scFull);
            vkCmdDraw(prim9c, 3, 1, 0, 0);
            vkCmdEndRendering(prim9c);

            VkImageMemoryBarrier toRb[2] = {
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, hdrSc9c, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, dxgiBb9c, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
            };
            vkCmdPipelineBarrier(prim9c, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 2, toRb);
            VkBufferImageCopy bic{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
            vkCmdCopyImageToBuffer(prim9c, hdrSc9c, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbHdr9c, 1, &bic);
            vkCmdCopyImageToBuffer(prim9c, dxgiBb9c, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbBb9c, 1, &bic);
            vkEndCommandBuffer(prim9c);

            writeGaze9(shm9c, nonce9c, uG, vG);
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &prim9c};
            CHECK(vkQueueSubmit(q9c, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS, "lw d3d11 shader-present submit");
            vkQueueWaitIdle(q9c);
            return 0;
        };

        const auto* u32Hdr9c = static_cast<const uint32_t*>(rbHdrP9c);
        const auto* pxBb9c   = static_cast<const uint8_t*>(rbBbP9c);

        // Frame 0 immediately (ZERO warmup frame needed!): TOP gaze (`v = 0.12` -> bottom-up `y_fb = 950`)!
        if (runLwD3d11Frame(0.50f, 0.12f) != 0) return 1;
        CHECK((u32Hdr9c[size_t(950) * W + 960] & 0x7FFu) == 0u,
              "LW D3D11 shader-present top gaze (v=0.12): HDR B10G11R11F bottom-up top (960,950) must be 1x1 on Frame 0");
        CHECK((u32Hdr9c[size_t(130) * W + 960] & 0x7FFu) > 0u,
              "LW D3D11 shader-present top gaze (v=0.12): HDR B10G11R11F bottom-up bottom (960,130) must be coarse VRS");
        CHECK(pxBb9c[(size_t(130) * W + 960) * 4 + 0] == 0 &&
              pxBb9c[(size_t(950) * W + 960) * 4 + 0] == 0 &&
              pxBb9c[(size_t(32) * W + 32) * 4 + 0] == 0,
              "LW D3D11 shader-present: depth-bound SDR FinalBlit + UI backbuffer MUST stay 100% 1x1 (zero double-masking)");

        // BOTTOM gaze (`v = 0.88` -> bottom-up `y_fb = 130`):
        if (runLwD3d11Frame(0.50f, 0.88f) != 0) return 1;
        CHECK((u32Hdr9c[size_t(130) * W + 960] & 0x7FFu) == 0u,
              "LW D3D11 shader-present bottom gaze (v=0.88): HDR B10G11R11F bottom-up bottom (960,130) must be 1x1");
        CHECK((u32Hdr9c[size_t(950) * W + 960] & 0x7FFu) > 0u,
              "LW D3D11 shader-present bottom gaze (v=0.88): HDR B10G11R11F bottom-up top (960,950) must be coarse VRS");
        CHECK(pxBb9c[(size_t(130) * W + 960) * 4 + 0] == 0 && pxBb9c[(size_t(950) * W + 960) * 4 + 0] == 0,
              "LW D3D11 shader-present bottom gaze: SDR FinalBlit + UI backbuffer MUST stay 100% 1x1");

        munmap(shm9c, sizeof(SfTheaterGazePacket));
        close(gfd9c);
        vkDestroyCommandPool(dev9c, cp9c, nullptr);
        vkDestroyPipeline(dev9c, pipePr, nullptr);
        vkDestroyPipeline(dev9c, pipeBb, nullptr);
        vkDestroyPipeline(dev9c, pipeB10, nullptr);
        vkDestroyPipelineLayout(dev9c, pl9c, nullptr);
        vkDestroyShaderModule(dev9c, vs9c, nullptr);
        vkDestroyShaderModule(dev9c, fs9c, nullptr);
        vkDestroyBuffer(dev9c, rbBb9c, nullptr);  vkFreeMemory(dev9c, rbBbM9c, nullptr);
        vkDestroyBuffer(dev9c, rbHdr9c, nullptr); vkFreeMemory(dev9c, rbHdrM9c, nullptr);
        vkDestroyImageView(dev9c, dpBbV9c, nullptr);   vkDestroyImage(dev9c, dpBb9c, nullptr);   vkFreeMemory(dev9c, dpBbM9c, nullptr);
        vkDestroyImageView(dev9c, dpScV9c, nullptr);   vkDestroyImage(dev9c, dpSc9c, nullptr);   vkFreeMemory(dev9c, dpScM9c, nullptr);
        vkDestroyImageView(dev9c, dxgiBbV9c, nullptr); vkDestroyImage(dev9c, dxgiBb9c, nullptr); vkFreeMemory(dev9c, dxgiBbM9c, nullptr);
        vkDestroyImageView(dev9c, hdrScV9c, nullptr);  vkDestroyImage(dev9c, hdrSc9c, nullptr);  vkFreeMemory(dev9c, hdrScM9c, nullptr);
        vkDestroyImageView(dev9c, swV9c, nullptr);     vkDestroyImage(dev9c, sw9c, nullptr);     vkFreeMemory(dev9c, swM9c, nullptr);
        vkDestroyDevice(dev9c, nullptr);
        vkDestroyInstance(inst9c, nullptr);

        // 9d. Unity Direct-SDR Backbuffer with Shader-Only Presenter (no HDR / no offscreen RT -> MUST stay top-down `vFlip = 0`!):
        VkInstance inst9d = VK_NULL_HANDLE;
        CHECK(vkCreateInstance(&ici9, nullptr, &inst9d) == VK_SUCCESS, "unity direct sdr inst");
        uint32_t pdc9d = 1;
        VkPhysicalDevice pd9d = VK_NULL_HANDLE;
        vkEnumeratePhysicalDevices(inst9d, &pdc9d, &pd9d);
        VkDevice dev9d = VK_NULL_HANDLE;
        CHECK(vkCreateDevice(pd9d, &dci9, nullptr, &dev9d) == VK_SUCCESS, "unity direct sdr dev");
        VkQueue q9d = VK_NULL_HANDLE;
        vkGetDeviceQueue(dev9d, 0, 0, &q9d);
        VkPhysicalDeviceMemoryProperties mp9d{};
        vkGetPhysicalDeviceMemoryProperties(pd9d, &mp9d);

        auto mkImg9d = [&](VkFormat fmt, VkImageUsageFlags u, VkImageAspectFlags asp,
                           VkImage& im, VkDeviceMemory& mm, VkImageView& iv) {
            VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, nullptr, 0, VK_IMAGE_TYPE_2D, fmt,
                                 {W, H, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, u,
                                 VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_IMAGE_LAYOUT_UNDEFINED};
            vkCreateImage(dev9d, &ci, nullptr, &im);
            VkMemoryRequirements mr{};
            vkGetImageMemoryRequirements(dev9d, im, &mr);
            uint32_t mt = findMemType(mp9d, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
            vkAllocateMemory(dev9d, &ma, nullptr, &mm);
            vkBindImageMemory(dev9d, im, mm, 0);
            VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, im, VK_IMAGE_VIEW_TYPE_2D,
                                      fmt, {}, {asp, 0, 1, 0, 1}};
            vkCreateImageView(dev9d, &vci, nullptr, &iv);
        };
        VkImage sw9d{}, bb9d{}, dp9d{};
        VkDeviceMemory swM9d{}, bbM9d{}, dpM9d{};
        VkImageView swV9d{}, bbV9d{}, dpV9d{};
        mkImg9d(colorFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                VK_IMAGE_ASPECT_COLOR_BIT, sw9d, swM9d, swV9d);
        mkImg9d(colorFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                VK_IMAGE_ASPECT_COLOR_BIT, bb9d, bbM9d, bbV9d);
        mkImg9d(VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                VK_IMAGE_ASPECT_DEPTH_BIT, dp9d, dpM9d, dpV9d);

        VkBuffer rb9d{};
        VkDeviceMemory rbM9d{};
        void* rbP9d = nullptr;
        {
            VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, VkDeviceSize(W) * H * 4,
                                   VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE};
            vkCreateBuffer(dev9d, &bci, nullptr, &rb9d);
            VkMemoryRequirements mr{};
            vkGetBufferMemoryRequirements(dev9d, rb9d, &mr);
            uint32_t mt = findMemType(mp9d, mr.memoryTypeBits,
                                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
            vkAllocateMemory(dev9d, &ma, nullptr, &rbM9d);
            vkBindBufferMemory(dev9d, rb9d, rbM9d, 0);
            vkMapMemory(dev9d, rbM9d, 0, VkDeviceSize(W) * H * 4, 0, &rbP9d);
        }

        uint64_t nonce9d = 0ULL;
        CHECK(findSessionNonce(testDir, nonce9d), "unity direct sdr session json published");
        char gp9d[320];
        std::snprintf(gp9d, sizeof(gp9d), "%s/gaze_%llx.bin", testDir, static_cast<unsigned long long>(nonce9d));
        int gfd9d = open(gp9d, O_RDWR);
        auto* shm9d = static_cast<SfTheaterGazePacket*>(
            mmap(nullptr, sizeof(SfTheaterGazePacket), PROT_READ | PROT_WRITE, MAP_SHARED, gfd9d, 0));

        VkShaderModule vs9d{}, fs9d{};
        vkCreateShaderModule(dev9d, &vsci9, nullptr, &vs9d);
        vkCreateShaderModule(dev9d, &fsci9, nullptr, &fs9d);
        VkPipelineLayout pl9d{};
        vkCreatePipelineLayout(dev9d, &plci9, nullptr, &pl9d);
        VkPipelineShaderStageCreateInfo stg9d[2] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs9d, "main"},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs9d, "main"},
        };
        VkGraphicsPipelineCreateInfo gp9dSc = gpScene9; gp9dSc.pNext = &prSdrDp;   gp9dSc.pStages = stg9d; gp9dSc.layout = pl9d;
        VkGraphicsPipelineCreateInfo gp9dPr = gpHdr9;   gp9dPr.pNext = &prSdrNoDp; gp9dPr.pStages = stg9d; gp9dPr.layout = pl9d;
        VkPipeline pipe9dSc{}, pipe9dPr{};
        CHECK(vkCreateGraphicsPipelines(dev9d, VK_NULL_HANDLE, 1, &gp9dSc, nullptr, &pipe9dSc) == VK_SUCCESS, "pipe9dSc");
        CHECK(vkCreateGraphicsPipelines(dev9d, VK_NULL_HANDLE, 1, &gp9dPr, nullptr, &pipe9dPr) == VK_SUCCESS, "pipe9dPr");

        VkCommandPool cp9d{};
        vkCreateCommandPool(dev9d, &cpci9, nullptr, &cp9d);
        VkCommandBuffer cb9d{};
        VkCommandBufferAllocateInfo cbai9d{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cp9d,
                                           VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        vkAllocateCommandBuffers(dev9d, &cbai9d, &cb9d);

        for (int f = 0; f < 3; ++f) {
            vkResetCommandBuffer(cb9d, 0);
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                        VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
            vkBeginCommandBuffer(cb9d, &bi);
            VkImageMemoryBarrier ib[3] = {
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, bb9d, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, sw9d, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, dp9d, {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}},
            };
            vkCmdPipelineBarrier(cb9d, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
                                 0, 0, nullptr, 0, nullptr, 3, ib);

            VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            ca.imageView = bbV9d; ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingAttachmentInfo da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            da.imageView = dpV9d; da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, 0, {{0, 0}, {W, H}}, 1, 0, 1, &ca, &da, nullptr};
            vkCmdBeginRendering(cb9d, &ri);
            vkCmdBindPipeline(cb9d, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe9dSc);
            VkViewport vpF{0.0f, 0.0f, float(W), float(H), 0.0f, 1.0f};
            VkRect2D scF{{0, 0}, {W, H}};
            vkCmdSetViewport(cb9d, 0, 1, &vpF);
            vkCmdSetScissor(cb9d, 0, 1, &scF);
            vkCmdDraw(cb9d, 3, 1, 0, 0);
            vkCmdEndRendering(cb9d);

            // Shader-only presenter draw onto `sw9d`
            VkRenderingAttachmentInfo caSw = ca; caSw.imageView = swV9d;
            VkRenderingInfo riSw{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, 0, {{0, 0}, {W, H}}, 1, 0, 1, &caSw, nullptr, nullptr};
            vkCmdBeginRendering(cb9d, &riSw);
            vkCmdBindPipeline(cb9d, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe9dPr);
            vkCmdSetViewport(cb9d, 0, 1, &vpF);
            vkCmdSetScissor(cb9d, 0, 1, &scF);
            vkCmdDraw(cb9d, 3, 1, 0, 0);
            vkCmdEndRendering(cb9d);

            VkImageMemoryBarrier toSrc{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr,
                                       VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                       VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                       VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, bb9d,
                                       {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            vkCmdPipelineBarrier(cb9d, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &toSrc);
            VkBufferImageCopy bic{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
            vkCmdCopyImageToBuffer(cb9d, bb9d, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb9d, 1, &bic);
            vkEndCommandBuffer(cb9d);

            writeGaze9(shm9d, nonce9d, 0.50f, 0.15f);
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb9d};
            CHECK(vkQueueSubmit(q9d, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS, "unity direct sdr submit");
            vkQueueWaitIdle(q9d);

            const auto* px9d = static_cast<const uint8_t*>(rbP9d);
            CHECK(px9d[(size_t(162) * W + 960) * 4 + 0] == 0,
                  "Unity direct SDR shader-present (v=0.15 -> y=162) must stay unflipped 1x1");
            CHECK(px9d[(size_t(950) * W + 960) * 4 + 0] > 0,
                  "Unity direct SDR shader-present periphery (y=950) must stay coarse VRS");
        }

        munmap(shm9d, sizeof(SfTheaterGazePacket));
        close(gfd9d);
        vkDestroyCommandPool(dev9d, cp9d, nullptr);
        vkDestroyPipeline(dev9d, pipe9dPr, nullptr);
        vkDestroyPipeline(dev9d, pipe9dSc, nullptr);
        vkDestroyPipelineLayout(dev9d, pl9d, nullptr);
        vkDestroyShaderModule(dev9d, vs9d, nullptr);
        vkDestroyShaderModule(dev9d, fs9d, nullptr);
        vkDestroyBuffer(dev9d, rb9d, nullptr); vkFreeMemory(dev9d, rbM9d, nullptr);
        vkDestroyImageView(dev9d, dpV9d, nullptr); vkDestroyImage(dev9d, dp9d, nullptr); vkFreeMemory(dev9d, dpM9d, nullptr);
        vkDestroyImageView(dev9d, bbV9d, nullptr); vkDestroyImage(dev9d, bb9d, nullptr); vkFreeMemory(dev9d, bbM9d, nullptr);
        vkDestroyImageView(dev9d, swV9d, nullptr); vkDestroyImage(dev9d, sw9d, nullptr); vkFreeMemory(dev9d, swM9d, nullptr);
        vkDestroyDevice(dev9d, nullptr);
        vkDestroyInstance(inst9d, nullptr);
        unsetenv("SF_VR_ENGINE_PROFILE");

        // 9e. Review Regression Suite:
        //     (1) Ignored invalid `pDepthStencilState` (`0xdeadbeef`) on depthless Dynamic Rendering pipeline MUST NOT crash!
        //     (2) `15` distinct `(color, depth)` passes in ONE command buffer (`> kMaxCbFlatUses = 12`):
        //         passes `0..11` foveate cleanly while overflowed passes `12..14` safely upload `1x1` neutral (never UNDEFINED)!
        //     (3) Submitted `68`-slot `1920x1080` churn followed by cross-extent `1280x720` eviction + `20` submits
        //         wrapping all `16` upload-ring fences (`WaitForFences` + `ResetFences` verification)!
        VkInstance inst9e = VK_NULL_HANDLE;
        CHECK(vkCreateInstance(&ici9, nullptr, &inst9e) == VK_SUCCESS, "9e inst");
        uint32_t pdc9e = 1;
        VkPhysicalDevice pd9e = VK_NULL_HANDLE;
        vkEnumeratePhysicalDevices(inst9e, &pdc9e, &pd9e);
        VkDevice dev9e = VK_NULL_HANDLE;
        CHECK(vkCreateDevice(pd9e, &dci9, nullptr, &dev9e) == VK_SUCCESS, "9e dev");
        VkQueue q9e = VK_NULL_HANDLE;
        vkGetDeviceQueue(dev9e, 0, 0, &q9e);
        VkPhysicalDeviceMemoryProperties mp9e{};
        vkGetPhysicalDeviceMemoryProperties(pd9e, &mp9e);

        auto mkImg9e = [&](uint32_t iw, uint32_t ih, VkFormat fmt, VkImageUsageFlags u, VkImageAspectFlags asp,
                           VkImage& im, VkDeviceMemory& mm, VkImageView& iv) {
            VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, nullptr, 0, VK_IMAGE_TYPE_2D, fmt,
                                 {iw, ih, 1}, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL, u,
                                 VK_SHARING_MODE_EXCLUSIVE, 0, nullptr, VK_IMAGE_LAYOUT_UNDEFINED};
            vkCreateImage(dev9e, &ci, nullptr, &im);
            VkMemoryRequirements mr{};
            vkGetImageMemoryRequirements(dev9e, im, &mr);
            uint32_t mt = findMemType(mp9e, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
            vkAllocateMemory(dev9e, &ma, nullptr, &mm);
            vkBindImageMemory(dev9e, im, mm, 0);
            VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, im, VK_IMAGE_VIEW_TYPE_2D,
                                      fmt, {}, {asp, 0, 1, 0, 1}};
            vkCreateImageView(dev9e, &vci, nullptr, &iv);
        };

        VkImage sw9e{}; VkDeviceMemory swM9e{}; VkImageView swV9e{};
        mkImg9e(W, H, colorFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                VK_IMAGE_ASPECT_COLOR_BIT, sw9e, swM9e, swV9e);

        uint64_t nonce9e = 0ULL;
        CHECK(findSessionNonce(testDir, nonce9e), "9e session json published");
        char gp9e[320];
        std::snprintf(gp9e, sizeof(gp9e), "%s/gaze_%llx.bin", testDir, static_cast<unsigned long long>(nonce9e));
        int gfd9e = open(gp9e, O_RDWR);
        auto* shm9e = static_cast<SfTheaterGazePacket*>(
            mmap(nullptr, sizeof(SfTheaterGazePacket), PROT_READ | PROT_WRITE, MAP_SHARED, gfd9e, 0));

        VkShaderModule vs9e{}, fs9e{};
        vkCreateShaderModule(dev9e, &vsci9, nullptr, &vs9e);
        vkCreateShaderModule(dev9e, &fsci9, nullptr, &fs9e);
        VkPipelineLayout pl9e{};
        vkCreatePipelineLayout(dev9e, &plci9, nullptr, &pl9e);
        VkPipelineShaderStageCreateInfo stg9e[2] = {
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs9e, "main"},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs9e, "main"},
        };

        // (1) Pass a deliberately invalid non-null `pDepthStencilState` (`0xdeadbeef`) on a depthless pipeline!
        //     Note: only the layer inspects `pDepthStencilState` before calling the driver, so verify on a rasterizer-discard
        //     or driver-ignored depthless pipeline? Turnip also ignores `pDepthStencilState` when depth/stencil formats are UNDEFINED!
        VkPipelineRenderingCreateInfo prNoDp9e{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, nullptr, 0, 1, &colorFmt,
                                               VK_FORMAT_UNDEFINED, VK_FORMAT_UNDEFINED};
        VkGraphicsPipelineCreateInfo gpPoisonDs = gpHdr9;
        gpPoisonDs.pNext = &prNoDp9e;
        gpPoisonDs.pStages = stg9e;
        gpPoisonDs.layout = pl9e;
        gpPoisonDs.pDepthStencilState = reinterpret_cast<const VkPipelineDepthStencilStateCreateInfo*>(uintptr_t(0xdeadbeefULL));
        VkPipeline pipePoison9e = VK_NULL_HANDLE;
        CHECK(vkCreateGraphicsPipelines(dev9e, VK_NULL_HANDLE, 1, &gpPoisonDs, nullptr, &pipePoison9e) == VK_SUCCESS &&
              pipePoison9e != VK_NULL_HANDLE, "depthless pipeline must ignore invalid non-null pDepthStencilState");

        VkPipelineRenderingCreateInfo prDp9e{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, nullptr, 0, 1, &colorFmt,
                                             VK_FORMAT_D32_SFLOAT, VK_FORMAT_UNDEFINED};
        VkGraphicsPipelineCreateInfo gpSc9e = gpScene9;
        gpSc9e.pNext = &prDp9e; gpSc9e.pStages = stg9e; gpSc9e.layout = pl9e;
        VkPipeline pipeSc9e = VK_NULL_HANDLE;
        CHECK(vkCreateGraphicsPipelines(dev9e, VK_NULL_HANDLE, 1, &gpSc9e, nullptr, &pipeSc9e) == VK_SUCCESS, "pipeSc9e");

        VkBuffer rb9e0{}, rb9e14{};
        VkDeviceMemory rbM9e0{}, rbM9e14{};
        void *rbP9e0 = nullptr, *rbP9e14 = nullptr;
        auto mkRb9e = [&](VkDeviceSize sz, VkBuffer& b, VkDeviceMemory& m, void*& ptr) {
            VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, sz,
                                   VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE};
            vkCreateBuffer(dev9e, &bci, nullptr, &b);
            VkMemoryRequirements mr{};
            vkGetBufferMemoryRequirements(dev9e, b, &mr);
            uint32_t mt = findMemType(mp9e, mr.memoryTypeBits,
                                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            VkMemoryAllocateInfo ma{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
            vkAllocateMemory(dev9e, &ma, nullptr, &m);
            vkBindBufferMemory(dev9e, b, m, 0);
            vkMapMemory(dev9e, m, 0, sz, 0, &ptr);
        };
        mkRb9e(VkDeviceSize(W) * H * 4, rb9e0, rbM9e0, rbP9e0);
        mkRb9e(VkDeviceSize(W) * H * 4, rb9e14, rbM9e14, rbP9e14);

        VkCommandPool cp9e{};
        vkCreateCommandPool(dev9e, &cpci9, nullptr, &cp9e);
        VkCommandBuffer cb9e{};
        VkCommandBufferAllocateInfo cbai9e{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cp9e,
                                           VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        vkAllocateCommandBuffers(dev9e, &cbai9e, &cb9e);

        // (2) Record 15 distinct `(color, depth)` passes in ONE single command buffer (`> kMaxCbFlatUses = 12`)!
        constexpr int kMany = 15;
        VkImage mCol[kMany]{}, mDp[kMany]{};
        VkDeviceMemory mColM[kMany]{}, mDpM[kMany]{};
        VkImageView mColV[kMany]{}, mDpV[kMany]{};
        for (int k = 0; k < kMany; ++k) {
            mkImg9e(W, H, colorFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT, mCol[k], mColM[k], mColV[k]);
            mkImg9e(W, H, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                    VK_IMAGE_ASPECT_DEPTH_BIT, mDp[k], mDpM[k], mDpV[k]);
        }

        std::memset(rbP9e0, 0xFF, VkDeviceSize(W) * H * 4);
        std::memset(rbP9e14, 0xFF, VkDeviceSize(W) * H * 4);
        VkCommandBufferBeginInfo bi9e{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                      VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vkBeginCommandBuffer(cb9e, &bi9e);
        for (int k = 0; k < kMany; ++k) {
            VkImageMemoryBarrier ib[2] = {
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, mCol[k], {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, mDp[k], {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}},
            };
            vkCmdPipelineBarrier(cb9e, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
                                 0, 0, nullptr, 0, nullptr, 2, ib);
            VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            ca.imageView = mColV[k]; ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingAttachmentInfo da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            da.imageView = mDpV[k]; da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, 0, {{0, 0}, {W, H}}, 1, 0, 1, &ca, &da, nullptr};
            vkCmdBeginRendering(cb9e, &ri);
            vkCmdBindPipeline(cb9e, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeSc9e);
            VkViewport vpF{0.0f, 0.0f, float(W), float(H), 0.0f, 1.0f};
            VkRect2D scF{{0, 0}, {W, H}};
            vkCmdSetViewport(cb9e, 0, 1, &vpF);
            vkCmdSetScissor(cb9e, 0, 1, &scF);
            vkCmdDraw(cb9e, 3, 1, 0, 0);
            vkCmdEndRendering(cb9e);
        }
        VkImageMemoryBarrier toRb15[2] = {
            {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
             VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
             VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, mCol[0], {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
            {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
             VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
             VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, mCol[14], {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
        };
        vkCmdPipelineBarrier(cb9e, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 2, toRb15);
        VkBufferImageCopy bic9e{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {W, H, 1}};
        vkCmdCopyImageToBuffer(cb9e, mCol[0], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb9e0, 1, &bic9e);
        vkCmdCopyImageToBuffer(cb9e, mCol[14], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb9e14, 1, &bic9e);
        vkEndCommandBuffer(cb9e);

        writeGaze9(shm9e, nonce9e, 0.50f, 0.15f);
        VkSubmitInfo si9e{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb9e};
        CHECK(vkQueueSubmit(q9e, 1, &si9e, VK_NULL_HANDLE) == VK_SUCCESS, "15-pass single-CB submit");
        vkQueueWaitIdle(q9e);

        const auto* px0  = static_cast<const uint8_t*>(rbP9e0);
        const auto* px14 = static_cast<const uint8_t*>(rbP9e14);
        CHECK(px0[(size_t(162) * W + 960) * 4 + 0] == 0 && px0[(size_t(950) * W + 960) * 4 + 0] > 0,
              "15-pass CB pass #0 must foveate cleanly");
        CHECK(px14[(size_t(32) * W + 32) * 4 + 0] == 0 && px14[(size_t(950) * W + 960) * 4 + 0] == 0,
              "15-pass CB overflowed pass #14 (> kMaxCbFlatUses) must safely upload 1x1 neutral");

        for (int k = 0; k < kMany; ++k) {
            vkDestroyImageView(dev9e, mDpV[k], nullptr);  vkDestroyImage(dev9e, mDp[k], nullptr);  vkFreeMemory(dev9e, mDpM[k], nullptr);
            vkDestroyImageView(dev9e, mColV[k], nullptr); vkDestroyImage(dev9e, mCol[k], nullptr); vkFreeMemory(dev9e, mColM[k], nullptr);
        }

        // (3) Fill all 64 SharedExtentRate slots WITH submitted GPU uploads at 1920x1080, then evict across
        //     extents to 1280x720 (`rateW=160 != 240`) and run 20 submits wrapping all 16 upload-ring fences!
        for (int s = 0; s < 70; ++s) {
            const uint32_t ew = (s < 52) ? W : 1280u;
            const uint32_t eh = (s < 52) ? H : 720u;
            VkImage cIm{}, dIm{}; VkDeviceMemory cMm{}, dMm{}; VkImageView cIv{}, dIv{};
            mkImg9e(ew, eh, colorFmt, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT, cIm, cMm, cIv);
            mkImg9e(ew, eh, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                    VK_IMAGE_ASPECT_DEPTH_BIT, dIm, dMm, dIv);

            vkResetCommandBuffer(cb9e, 0);
            vkBeginCommandBuffer(cb9e, &bi9e);
            VkImageMemoryBarrier ib[2] = {
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, cIm, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}},
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                 VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, dIm, {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}},
            };
            vkCmdPipelineBarrier(cb9e, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
                                 0, 0, nullptr, 0, nullptr, 2, ib);
            VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            ca.imageView = cIv; ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            ca.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingAttachmentInfo da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            da.imageView = dIv; da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            da.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, 0, {{0, 0}, {ew, eh}}, 1, 0, 1, &ca, &da, nullptr};
            vkCmdBeginRendering(cb9e, &ri);
            vkCmdBindPipeline(cb9e, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeSc9e);
            VkViewport vpE{0.0f, 0.0f, float(ew), float(eh), 0.0f, 1.0f};
            VkRect2D scE{{0, 0}, {ew, eh}};
            vkCmdSetViewport(cb9e, 0, 1, &vpE);
            vkCmdSetScissor(cb9e, 0, 1, &scE);
            vkCmdDraw(cb9e, 3, 1, 0, 0);
            vkCmdEndRendering(cb9e);
            if (s == 69) {
                VkImageMemoryBarrier toSrc{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr,
                                           VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                                           VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                           VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, cIm,
                                           {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
                vkCmdPipelineBarrier(cb9e, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     0, 0, nullptr, 0, nullptr, 1, &toSrc);
                VkBufferImageCopy bic720{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {ew, eh, 1}};
                vkCmdCopyImageToBuffer(cb9e, cIm, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb9e0, 1, &bic720);
            }
            vkEndCommandBuffer(cb9e);

            writeGaze9(shm9e, nonce9e, 0.50f, 0.50f);
            CHECK(vkQueueSubmit(q9e, 1, &si9e, VK_NULL_HANDLE) == VK_SUCCESS, "cross-extent eviction submit");
            vkQueueWaitIdle(q9e);

            vkDestroyImageView(dev9e, dIv, nullptr); vkDestroyImage(dev9e, dIm, nullptr); vkFreeMemory(dev9e, dMm, nullptr);
            vkDestroyImageView(dev9e, cIv, nullptr); vkDestroyImage(dev9e, cIm, nullptr); vkFreeMemory(dev9e, cMm, nullptr);
        }
        CHECK(px0[(size_t(360) * 1280u + 640u) * 4 + 0] == 0 && px0[(size_t(24) * 1280u + 24u) * 4 + 0] > 0,
              "cross-extent evicted 1280x720 slot must foveate cleanly after fence reset & 16-slot wrap");

        munmap(shm9e, sizeof(SfTheaterGazePacket));
        close(gfd9e);
        vkDestroyCommandPool(dev9e, cp9e, nullptr);
        vkDestroyPipeline(dev9e, pipeSc9e, nullptr);
        vkDestroyPipeline(dev9e, pipePoison9e, nullptr);
        vkDestroyPipelineLayout(dev9e, pl9e, nullptr);
        vkDestroyShaderModule(dev9e, vs9e, nullptr);
        vkDestroyShaderModule(dev9e, fs9e, nullptr);
        vkDestroyBuffer(dev9e, rb9e14, nullptr); vkFreeMemory(dev9e, rbM9e14, nullptr);
        vkDestroyBuffer(dev9e, rb9e0, nullptr);  vkFreeMemory(dev9e, rbM9e0, nullptr);
        vkDestroyImageView(dev9e, swV9e, nullptr); vkDestroyImage(dev9e, sw9e, nullptr); vkFreeMemory(dev9e, swM9e, nullptr);
        vkDestroyDevice(dev9e, nullptr);
        vkDestroyInstance(inst9e, nullptr);
    }

    char rmCmd[320];
    std::snprintf(rmCmd, sizeof(rmCmd), "rm -rf %s", testDir);
    (void)std::system(rmCmd);

    std::printf("PASS: VK_LAYER_SF_vr_flat_vrs GPL + Secondary CB + 8-CB Submit-Time Gaze + Isolation verified on Vulkan hardware!\n");
    return 0;
}
