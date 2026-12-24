// Hardware Vulkan conformance test for Phase 4: VK_LAYER_SF_vr_compositor (libVkLayer_SF_vr_compositor.so)
// Verifies on real Adreno 750 / Turnip hardware:
//   1. Non-target process gate (zero interception when SF_VR_COMP_FORCE is unset and comm != "vrcompositor")
//   2. Zero false positives on fsharp_2d_ps.spv and fsharp_vr_depth_ps.spv
//   3. Exact ABI & pipeline creation match against /opt/steamvr/resources/shaders/vulkan/fsharp_vr_ps.spv (12 variants)
//   4. Live zero-restart vkCmdBindPipeline hot-switching (compfuse=0 -> compfuse=1 -> hud=1) + pixel & alpha verification

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <time.h>
#include <unistd.h>
#include <vector>
#include <vulkan/vulkan.h>

#include "../core/compositor_lease.h"

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            return 1;                                                                    \
        }                                                                                \
    } while (0)

namespace {

static std::vector<uint8_t> readBinFile(const char* path) {
    FILE* f = std::fopen(path, "rb");
    if (!f) return {};
    std::fseek(f, 0, SEEK_END);
    long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (sz <= 0) { std::fclose(f); return {}; }
    std::vector<uint8_t> buf(static_cast<size_t>(sz));
    if (std::fread(buf.data(), 1, buf.size(), f) != buf.size()) {
        std::fclose(f);
        return {};
    }
    std::fclose(f);
    return buf;
}

static std::string readTextFile(const char* path) {
    auto b = readBinFile(path);
    return std::string(reinterpret_cast<const char*>(b.data()), b.size());
}

static uint32_t findMemType(const VkPhysicalDeviceMemoryProperties& mp, uint32_t bits, VkMemoryPropertyFlags req) {
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & req) == req) return i;
    }
    return 0u;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "Usage: %s <test_vs.spv> <fsharp_vr_ps.spv>\n", argv[0]);
        return 2;
    }
    auto vsBytes = readBinFile(argv[1]);
    auto fsBytes = readBinFile(argv[2]);
    CHECK(!vsBytes.empty() && !fsBytes.empty());

    const char* leasePath  = "/tmp/sf_comp_test_lease.bin";
    const char* statusPath = "/tmp/sf_comp_test_status.json";
    unlink(leasePath);
    unlink(statusPath);
    setenv(kSfEnvCompositorLeaseFile, leasePath, 1);
    setenv("SF_VR_COMP_STATUS_FILE", statusPath, 1);
    unsetenv("SF_VR_COMP_ALLOW_HEURISTIC");

    auto monoNowNs = []() -> uint64_t {
        timespec ts = {0, 0};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
    };

    uint64_t seq = 1u;
    auto writeLease = [&](uint32_t appId, uint32_t scenePid, uint64_t ttlNs,
                          bool compfuse, bool isPassthru, bool fxaa, bool hud, uint8_t sharpTier,
                          uint8_t compAlgo = 0u) {
        SfCompositorLeasePacket pkt = {};
        pkt.magic           = kSfCompositorLeaseMagic;
        pkt.version         = kSfCompositorLeaseVersion;
        pkt.seq             = seq++;
        pkt.heartbeatMonoNs = monoNowNs();
        pkt.ttlNs           = ttlNs;
        pkt.activeAppId     = appId;
        pkt.scenePid        = scenePid;
        pkt.compFuse        = compfuse ? 1u : 0u;
        pkt.fxaa            = fxaa ? 1u : 0u;
        pkt.hud             = hud ? 1u : 0u;
        pkt.sharpTier       = sharpTier;
        pkt.isPassthru      = isPassthru ? 1u : 0u;
        pkt.compAlgo        = compAlgo;

        std::string tmp = std::string(leasePath) + ".tmp";
        int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        CHECK(fd >= 0);
        CHECK(write(fd, &pkt, sizeof(pkt)) == static_cast<ssize_t>(sizeof(pkt)));
        close(fd);
        CHECK(rename(tmp.c_str(), leasePath) == 0);
        timespec ts = {0, 120000000L}; // > 60 ms background poller interval
        nanosleep(&ts, nullptr);
        return 0;
    };

    // --- 1. Non-compositor process check: comm != "vrcompositor" and SF_VR_COMP_FORCE unset -> 0 interception ---
    unsetenv("SF_VR_COMP_FORCE");
    {
        const char* layerName = "VK_LAYER_SF_vr_compositor";
        VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "non_comp", 1, "non_comp", 1, VK_API_VERSION_1_2};
        VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app, 1, &layerName, 0, nullptr};
        VkInstance inst = VK_NULL_HANDLE;
        CHECK(vkCreateInstance(&ici, nullptr, &inst) == VK_SUCCESS);
        uint32_t pdc = 1;
        VkPhysicalDevice pd = VK_NULL_HANDLE;
        vkEnumeratePhysicalDevices(inst, &pdc, &pd);
        float prio = 1.0f;
        VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &prio};
        VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, nullptr, 0, 1, &qci, 0, nullptr, 0, nullptr, nullptr};
        VkDevice dev = VK_NULL_HANDLE;
        CHECK(vkCreateDevice(pd, &dci, nullptr, &dev) == VK_SUCCESS);
        VkShaderModuleCreateInfo smCi = {
            VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0,
            fsBytes.size(), reinterpret_cast<const uint32_t*>(fsBytes.data())
        };
        VkShaderModule sm = VK_NULL_HANDLE;
        CHECK(vkCreateShaderModule(dev, &smCi, nullptr, &sm) == VK_SUCCESS);
        CHECK(readTextFile(statusPath).empty()); // Must NOT intercept non-compositor processes!
        vkDestroyShaderModule(dev, sm, nullptr);
        vkDestroyDevice(dev, nullptr);
        vkDestroyInstance(inst, nullptr);
        std::printf("Check 1 passed: non-compositor process completely unhooked.\n");
    }

    // --- 2. Compositor mode (SF_VR_COMP_FORCE=1): negative checks + full pipeline & lease test ---
    // Start with NO lease file -> fail-closed stock Valve fsharp_vr_ps.spv!
    setenv("SF_VR_COMP_FORCE", "1", 1);
    unlink(leasePath);

    const char* layerName = "VK_LAYER_SF_vr_compositor";
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "comp_test", 1, "comp_test", 1, VK_API_VERSION_1_2};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app, 1, &layerName, 0, nullptr};
    VkInstance inst = VK_NULL_HANDLE;
    CHECK(vkCreateInstance(&ici, nullptr, &inst) == VK_SUCCESS);

    uint32_t pdc = 1;
    VkPhysicalDevice pd = VK_NULL_HANDLE;
    CHECK(vkEnumeratePhysicalDevices(inst, &pdc, &pd) == VK_SUCCESS && pdc >= 1);
    VkPhysicalDeviceMemoryProperties mp = {};
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, nullptr, 0, 1, &qci, 0, nullptr, 0, nullptr, nullptr};
    VkDevice dev = VK_NULL_HANDLE;
    CHECK(vkCreateDevice(pd, &dci, nullptr, &dev) == VK_SUCCESS);
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, 0, 0, &queue);

    // Negative check: fsharp_2d_ps.spv, fsharp_vr_depth_ps.spv, AND padded/modified fsharp_vr_ps.spv (without heuristic opt-in) MUST NOT match!
    for (const char* negPath : {"/opt/steamvr/resources/shaders/vulkan/fsharp_2d_ps.spv",
                                "/opt/steamvr/resources/shaders/vulkan/fsharp_vr_depth_ps.spv"}) {
        auto nb = readBinFile(negPath);
        if (!nb.empty()) {
            VkShaderModuleCreateInfo nci = {
                VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0,
                nb.size(), reinterpret_cast<const uint32_t*>(nb.data())
            };
            VkShaderModule nm = VK_NULL_HANDLE;
            CHECK(vkCreateShaderModule(dev, &nci, nullptr, &nm) == VK_SUCCESS);
            CHECK(readTextFile(statusPath).empty());
            vkDestroyShaderModule(dev, nm, nullptr);
        }
    }
    {
        // Append a valid 1-word SPIR-V OpNop (0x00010000) to alter size/FNV-1a hash: exact-hash default MUST reject!
        std::vector<uint8_t> padded = fsBytes;
        const uint8_t nopWord[4] = {0x00, 0x00, 0x01, 0x00};
        padded.insert(padded.end(), nopWord, nopWord + 4);
        VkShaderModuleCreateInfo pci = {
            VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0,
            padded.size(), reinterpret_cast<const uint32_t*>(padded.data())
        };
        VkShaderModule pm = VK_NULL_HANDLE;
        CHECK(vkCreateShaderModule(dev, &pci, nullptr, &pm) == VK_SUCCESS);
        CHECK(readTextFile(statusPath).empty());
        vkDestroyShaderModule(dev, pm, nullptr);
    }
    std::printf("Check 2 passed: fsharp_2d_ps.spv, fsharp_vr_depth_ps.spv, & unapproved hash variants ignored cleanly.\n");

    // Positive check: load Valve's actual fsharp_vr_ps.spv + test VS
    VkShaderModuleCreateInfo vsCi = {
        VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0,
        vsBytes.size(), reinterpret_cast<const uint32_t*>(vsBytes.data())
    };
    VkShaderModuleCreateInfo fsCi = {
        VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0,
        fsBytes.size(), reinterpret_cast<const uint32_t*>(fsBytes.data())
    };
    VkShaderModule vsMod = VK_NULL_HANDLE, fsMod = VK_NULL_HANDLE;
    CHECK(vkCreateShaderModule(dev, &vsCi, nullptr, &vsMod) == VK_SUCCESS);
    CHECK(vkCreateShaderModule(dev, &fsCi, nullptr, &fsMod) == VK_SUCCESS);
    std::string stAfterMod = readTextFile(statusPath);
    CHECK(stAfterMod.find("\"shader_matched\": true") != std::string::npos);

    // Exact DescriptorSetLayout matching vrcompositor Set 0: Bindings 4 (UBO), 5 (UBO), 9 (SampledImage[3]), 25 (Sampler)
    VkDescriptorSetLayoutBinding binds[4] = {
        {4,  VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {5,  VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {9,  VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  3, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
        {25, VK_DESCRIPTOR_TYPE_SAMPLER,        1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dslCi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 4, binds};
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    CHECK(vkCreateDescriptorSetLayout(dev, &dslCi, nullptr, &dsl) == VK_SUCCESS);

    VkPipelineLayoutCreateInfo plCi = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &dsl, 0, nullptr};
    VkPipelineLayout pl = VK_NULL_HANDLE;
    CHECK(vkCreatePipelineLayout(dev, &plCi, nullptr, &pl) == VK_SUCCESS);

    VkAttachmentDescription att = {};
    att.format = VK_FORMAT_B8G8R8A8_SRGB;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkAttachmentReference colorRef = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub = {};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &colorRef;
    VkRenderPassCreateInfo rpCi = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0, 1, &att, 1, &sub, 0, nullptr};
    VkRenderPass rp = VK_NULL_HANDLE;
    CHECK(vkCreateRenderPass(dev, &rpCi, nullptr, &rp) == VK_SUCCESS);

    VkPipelineShaderStageCreateInfo stages[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT,   vsMod, "main",    nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fsMod, "PS_main", nullptr},
    };
    VkPipelineVertexInputStateCreateInfo viCi = {};
    viCi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo iaCi = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
    VkViewport vp = {0, 0, 128.0f, 128.0f, 0.0f, 1.0f};
    VkRect2D sc = {{0, 0}, {128u, 128u}};
    VkPipelineViewportStateCreateInfo vpCi = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, &vp, 1, &sc};
    VkPipelineRasterizationStateCreateInfo rsCi = {};
    rsCi.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rsCi.polygonMode = VK_POLYGON_MODE_FILL;
    rsCi.cullMode = VK_CULL_MODE_NONE;
    rsCi.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo msCi = {};
    msCi.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    msCi.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cbAtt = {};
    cbAtt.blendEnable = VK_TRUE;
    cbAtt.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    cbAtt.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    cbAtt.colorBlendOp = VK_BLEND_OP_ADD;
    cbAtt.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    cbAtt.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    cbAtt.alphaBlendOp = VK_BLEND_OP_ADD;
    cbAtt.colorWriteMask = 0xFu;
    VkPipelineColorBlendStateCreateInfo cbCi = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, nullptr, 0, VK_FALSE, VK_LOGIC_OP_COPY, 1, &cbAtt, {}};

    VkGraphicsPipelineCreateInfo gpCi = {};
    gpCi.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gpCi.stageCount = 2;
    gpCi.pStages = stages;
    gpCi.pVertexInputState = &viCi;
    gpCi.pInputAssemblyState = &iaCi;
    gpCi.pViewportState = &vpCi;
    gpCi.pRasterizationState = &rsCi;
    gpCi.pMultisampleState = &msCi;
    gpCi.pColorBlendState = &cbCi;
    gpCi.layout = pl;
    gpCi.renderPass = rp;
    VkPipeline pipe = VK_NULL_HANDLE;
    CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpCi, nullptr, &pipe) == VK_SUCCESS);

    // Wait briefly for the async SCHED_OTHER background worker thread to finish compiling the 12 variants
    std::string stAfterPipe;
    for (int waitIter = 0; waitIter < 80; ++waitIter) {
        stAfterPipe = readTextFile(statusPath);
        if (stAfterPipe.find("\"pipelines_ready\": 12") != std::string::npos) break;
        timespec tsWait = {0, 20000000};
        nanosleep(&tsWait, nullptr);
    }
    std::printf("Compositor status after pipeline build:\n%s", stAfterPipe.c_str());
    CHECK(stAfterPipe.find("\"pipelines_ready\": 12") != std::string::npos);

    // Create 32x32 SRGB input texture (with a diagonal high-contrast wire + mid-contrast step) and 128x128 SRGB output target
    auto makeImg = [&](uint32_t w, uint32_t h, VkImageUsageFlags usage, VkImage& img, VkDeviceMemory& mem, VkImageView& view) -> bool {
        VkImageCreateInfo ici2 = {};
        ici2.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici2.imageType = VK_IMAGE_TYPE_2D;
        ici2.format = VK_FORMAT_B8G8R8A8_SRGB;
        ici2.extent = {w, h, 1};
        ici2.mipLevels = 1;
        ici2.arrayLayers = 1;
        ici2.samples = VK_SAMPLE_COUNT_1_BIT;
        ici2.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici2.usage = usage;
        if (vkCreateImage(dev, &ici2, nullptr, &img) != VK_SUCCESS) return false;
        VkMemoryRequirements mr = {};
        vkGetImageMemoryRequirements(dev, img, &mr);
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size,
                                    findMemType(mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
        if (vkAllocateMemory(dev, &mai, nullptr, &mem) != VK_SUCCESS) return false;
        if (vkBindImageMemory(dev, img, mem, 0) != VK_SUCCESS) return false;
        VkImageViewCreateInfo ivci = {};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = img;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = VK_FORMAT_B8G8R8A8_SRGB;
        ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        return vkCreateImageView(dev, &ivci, nullptr, &view) == VK_SUCCESS;
    };

    VkImage srcImg = VK_NULL_HANDLE, dstImg = VK_NULL_HANDLE;
    VkDeviceMemory srcMem = VK_NULL_HANDLE, dstMem = VK_NULL_HANDLE;
    VkImageView srcView = VK_NULL_HANDLE, dstView = VK_NULL_HANDLE;
    CHECK(makeImg(32, 32, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, srcImg, srcMem, srcView));
    CHECK(makeImg(128, 128, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, dstImg, dstMem, dstView));

    VkFramebufferCreateInfo fbCi = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0, rp, 1, &dstView, 128, 128, 1};
    VkFramebuffer fbo = VK_NULL_HANDLE;
    CHECK(vkCreateFramebuffer(dev, &fbCi, nullptr, &fbo) == VK_SUCCESS);

    VkSamplerCreateInfo samCi = {};
    samCi.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    samCi.magFilter = VK_FILTER_LINEAR;
    samCi.minFilter = VK_FILTER_LINEAR;
    samCi.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samCi.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VkSampler sampler = VK_NULL_HANDLE;
    CHECK(vkCreateSampler(dev, &samCi, nullptr, &sampler) == VK_SUCCESS);

    auto makeHostBuf = [&](VkDeviceSize sz, VkBufferUsageFlags usage, VkBuffer& b, VkDeviceMemory& m, void** mapped) -> bool {
        VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, sz, usage, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
        if (vkCreateBuffer(dev, &bci, nullptr, &b) != VK_SUCCESS) return false;
        VkMemoryRequirements mr = {};
        vkGetBufferMemoryRequirements(dev, b, &mr);
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size,
                                    findMemType(mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
        if (vkAllocateMemory(dev, &mai, nullptr, &m) != VK_SUCCESS) return false;
        if (vkBindBufferMemory(dev, b, m, 0) != VK_SUCCESS) return false;
        return vkMapMemory(dev, m, 0, sz, 0, mapped) == VK_SUCCESS;
    };

    VkBuffer ubo4 = VK_NULL_HANDLE, ubo5 = VK_NULL_HANDLE, upBuf = VK_NULL_HANDLE, rbBuf = VK_NULL_HANDLE;
    VkDeviceMemory ubo4Mem = VK_NULL_HANDLE, ubo5Mem = VK_NULL_HANDLE, upMem = VK_NULL_HANDLE, rbMem = VK_NULL_HANDLE;
    void *pUbo4 = nullptr, *pUbo5 = nullptr, *pUp = nullptr, *pRb = nullptr;
    CHECK(makeHostBuf(320, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, ubo4, ubo4Mem, &pUbo4));
    CHECK(makeHostBuf(160, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, ubo5, ubo5Mem, &pUbo5));
    CHECK(makeHostBuf(32 * 32 * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, upBuf, upMem, &pUp));
    CHECK(makeHostBuf(128 * 128 * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, rbBuf, rbMem, &pRb));

    std::memset(pUbo4, 0, 320);
    float* u4f = static_cast<float*>(pUbo4);
    u4f[192 / 4 + 0] = 1.0f; // colorScale.rgb = (1, 1, 1)
    u4f[192 / 4 + 1] = 1.0f;
    u4f[192 / 4 + 2] = 1.0f;

    std::memset(pUbo5, 0, 160);
    float* u5f = static_cast<float*>(pUbo5);
    u5f[80 / 4 + 0] = 1.0f / 32.0f; // viewportInfo.xy = invSize
    u5f[80 / 4 + 1] = 1.0f / 32.0f;
    u5f[80 / 4 + 2] = 32.0f;        // viewportInfo.zw = texSize
    u5f[80 / 4 + 3] = 32.0f;
    u5f[96 / 4]     = 2.0f;         // edgeSharpness = 2.0

    // Fill 32x32 input: bright sky (235) with a 1-px dark diagonal wire (x == y -> 25)
    auto* upPx = static_cast<uint8_t*>(pUp);
    for (uint32_t y = 0; y < 32; ++y) {
        for (uint32_t x = 0; x < 32; ++x) {
            uint8_t v = (x == y) ? 25u : 235u;
            uint8_t* px = upPx + (y * 32u + x) * 4u;
            px[0] = v; px[1] = v; px[2] = v; px[3] = 255u;
        }
    }

    VkDescriptorPoolSize poolSizes[3] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2},
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  3},
        {VK_DESCRIPTOR_TYPE_SAMPLER,        1},
    };
    VkDescriptorPoolCreateInfo dpCi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 2, 3, poolSizes};
    VkDescriptorPool dp = VK_NULL_HANDLE;
    CHECK(vkCreateDescriptorPool(dev, &dpCi, nullptr, &dp) == VK_SUCCESS);
    VkDescriptorSetAllocateInfo dsAi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, dp, 1, &dsl};
    VkDescriptorSet ds = VK_NULL_HANDLE;
    CHECK(vkAllocateDescriptorSets(dev, &dsAi, &ds) == VK_SUCCESS);

    VkDescriptorBufferInfo dbi4 = {ubo4, 0, 320};
    VkDescriptorBufferInfo dbi5 = {ubo5, 0, 160};
    VkDescriptorImageInfo diImgs[3] = {
        {VK_NULL_HANDLE, srcView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {VK_NULL_HANDLE, srcView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {VK_NULL_HANDLE, srcView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
    };
    VkDescriptorImageInfo diSam = {sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
    VkWriteDescriptorSet writes[4] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 4,  0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &dbi4, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 5,  0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &dbi5, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 9,  0, 3, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  diImgs,  nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ds, 25, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLER,        &diSam,  nullptr, nullptr},
    };
    vkUpdateDescriptorSets(dev, 4, writes, 0, nullptr);

    VkCommandPoolCreateInfo cpCi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
    VkCommandPool cp = VK_NULL_HANDLE;
    CHECK(vkCreateCommandPool(dev, &cpCi, nullptr, &cp) == VK_SUCCESS);
    VkCommandBufferAllocateInfo cbAi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cp, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cb = VK_NULL_HANDLE;
    CHECK(vkAllocateCommandBuffers(dev, &cbAi, &cb) == VK_SUCCESS);

    VkCommandBufferBeginInfo cbbi = {};
    cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    vkBeginCommandBuffer(cb, &cbbi);
    VkImageMemoryBarrier b = {};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = srcImg;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    VkBufferImageCopy upBic = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {32, 32, 1}};
    vkCmdCopyBufferToImage(cb, upBuf, srcImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &upBic);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    vkEndCommandBuffer(cb);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb, 0, nullptr};
    CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
    vkQueueWaitIdle(queue);

    auto renderOnce = [&]() -> std::vector<uint8_t> {
        vkResetCommandBuffer(cb, 0);
        vkBeginCommandBuffer(cb, &cbbi);
        VkClearValue clr = {{{0.0f, 0.0f, 0.0f, 0.0f}}};
        VkRenderPassBeginInfo rpBi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, nullptr, rp, fbo, {{0, 0}, {128, 128}}, 1, &clr};
        vkCmdBeginRenderPass(cb, &rpBi, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &ds, 0, nullptr);
        vkCmdDraw(cb, 3, 1, 0, 0);
        vkCmdEndRenderPass(cb);
        VkMemoryBarrier gmemResolveBarrier = {
            VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT
        };
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 1, &gmemResolveBarrier, 0, nullptr, 0, nullptr);
        VkBufferImageCopy rbic = {0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {128, 128, 1}};
        vkCmdCopyImageToBuffer(cb, dstImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbBuf, 1, &rbic);
        vkEndCommandBuffer(cb);
        vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
        vkQueueWaitIdle(queue);
        const auto* p = static_cast<const uint8_t*>(pRb);
        return std::vector<uint8_t>(p, p + 128 * 128 * 4);
    };

    // Pass A: NO lease file -> fail-closed stock Valve fsharp_vr_ps.spv!
    auto stockImg = renderOnce();
    // Pass B: active lease (appid=658920, pid=self, passthru=1, compfuse=1, fxaa=1, hud=0) -> Calm SGSR v1 + Ridge FXAA!
    CHECK(writeLease(658920u, static_cast<uint32_t>(getpid()), 2000000000ULL, true, true, true, false, 1u) == 0);
    auto fusedImg = renderOnce();
    // Pass C: active lease with hud=1 -> Debug Foveal Contour variant!
    CHECK(writeLease(658920u, static_cast<uint32_t>(getpid()), 2000000000ULL, true, true, true, true, 1u) == 0);
    auto hudImg = renderOnce();
    timespec waitStat = {0, 120000000L};
    nanosleep(&waitStat, nullptr);

    std::string stFinal = readTextFile(statusPath);
    std::printf("Compositor status after lease swaps:\n%s", stFinal.c_str());
    CHECK(stFinal.find("\"lease_appid\": 658920") != std::string::npos);
    CHECK(stFinal.find("\"orig_binds\": 1") != std::string::npos);
    CHECK(stFinal.find("\"fused_binds\": 2") != std::string::npos);
    CHECK(stFinal.find("\"fxaa_on\": true") != std::string::npos);

    // Pass D: isPassthru=false (SGSR2/SGSR1 eye upscaler active) -> compositor MUST auto-disable redundant second FXAA pass!
    CHECK(writeLease(658920u, static_cast<uint32_t>(getpid()), 2000000000ULL, true, false, true, false, 2u) == 0);
    (void)renderOnce();
    nanosleep(&waitStat, nullptr);
    std::string stSgsr2 = readTextFile(statusPath);
    CHECK(stSgsr2.find("\"fxaa_on\": false") != std::string::npos);
    CHECK(stSgsr2.find("\"sharp_tier\": 2") != std::string::npos);
    CHECK(stSgsr2.find("\"fused_binds\": 3") != std::string::npos);

    // Pass E: Dead scenePid (99999999) -> immediate fail-closed fallback to stock fsharp_vr_ps.spv!
    CHECK(writeLease(658920u, 99999999u, 2000000000ULL, true, true, true, false, 1u) == 0);
    auto deadPidImg = renderOnce();
    nanosleep(&waitStat, nullptr);
    std::string stDeadPid = readTextFile(statusPath);
    CHECK(stDeadPid.find("\"compfuse_on\": false") != std::string::npos);
    CHECK(stDeadPid.find("\"orig_binds\": 2") != std::string::npos);
    CHECK(deadPidImg == stockImg);

    // Pass F: Expired lease TTL (150 ms TTL, wait 260 ms without heartbeat) -> fail-closed fallback to stock!
    CHECK(writeLease(658920u, static_cast<uint32_t>(getpid()), 150000000ULL, true, true, true, false, 1u) == 0);
    timespec waitExpire = {0, 260000000L};
    nanosleep(&waitExpire, nullptr);
    auto expiredImg = renderOnce();
    nanosleep(&waitStat, nullptr);
    std::string stExpired = readTextFile(statusPath);
    CHECK(stExpired.find("\"compfuse_on\": false") != std::string::npos);
    CHECK(stExpired.find("\"orig_binds\": 3") != std::string::npos);
    CHECK(expiredImg == stockImg);
    std::printf("Check 3 passed: lease TTL expiry & dead-PID both fail closed to stock Valve shader.\n");

    // Pass G: Compositor-Fused Crisp variant (appid=1079800, compAlgo=SF_COMP_ALGO_CRISP) -> FXAA forced off & crisp_pipelines_ready == 6!
    CHECK(writeLease(1079800u, static_cast<uint32_t>(getpid()), 2000000000ULL, true, true, true, false, 2u, SF_COMP_ALGO_CRISP) == 0);
    auto crispCompImg = renderOnce();
    nanosleep(&waitStat, nullptr);
    std::string stCrisp = readTextFile(statusPath);
    CHECK(stCrisp.find("\"crisp_pipelines_ready\": 6") != std::string::npos);
    CHECK(stCrisp.find("\"comp_algo\": \"crisp\"") != std::string::npos);
    CHECK(stCrisp.find("\"fxaa_on\": false") != std::string::npos);
    CHECK(crispCompImg != stockImg);
    CHECK(crispCompImg != fusedImg);

    // Verify Crisp steepening gain is governed by HUD sharpTier (not diluted when SteamVR edgeSharpness is low, e.g. 0.25f)
    u5f[96 / 4] = 0.25f;
    auto crispLowValveImg = renderOnce();
    u5f[96 / 4] = 2.0f;
    int maxValveDrift = 0;
    for (int i = 0; i < 128 * 128 * 4; ++i) {
        maxValveDrift = std::max(maxValveDrift, std::abs(int(crispCompImg[i]) - int(crispLowValveImg[i])));
    }
    std::printf("Crisp max pixel drift across edgeSharpness 2.0 vs 0.25: %d\n", maxValveDrift);
    CHECK(maxValveDrift <= 1);

    // Check sky flat region (x=96, y=32, inAlpha=1.0 at center/interior): exact brightness preservation
    int stockSkyG = stockImg[(32 * 128 + 96) * 4 + 1];
    int fusedSkyG = fusedImg[(32 * 128 + 96) * 4 + 1];
    std::printf("Sky flat region check: stockG=%d fusedG=%d\n", stockSkyG, fusedSkyG);
    CHECK(std::abs(stockSkyG - fusedSkyG) <= 2);

    // Check that Calm SGSR v1 + Ridge FXAA measurably modifies diagonal wire pixels vs stock raw linear SGSR1
    int diffPixels = 0;
    for (int i = 0; i < 128 * 128; ++i) {
        if (std::abs(int(stockImg[i * 4 + 1]) - int(fusedImg[i * 4 + 1])) >= 4) ++diffPixels;
    }
    std::printf("Diagonal wire pixels modified by Calm SGSRv1 + Ridge FXAA: %d\n", diffPixels);
    CHECK(diffPixels >= 40);

    // Check HUD magenta contour ring where test VS outputs inAlpha ~ 0.10 (near outer rim)
    int magentaPixels = 0;
    for (int i = 0; i < 128 * 128; ++i) {
        int bCh = hudImg[i * 4 + 0];
        int gCh = hudImg[i * 4 + 1];
        int rCh = hudImg[i * 4 + 2];
        if (rCh > 180 && bCh > 180 && gCh < 120) ++magentaPixels;
    }
    std::printf("HUD foveal rim contour magenta pixels: %d\n", magentaPixels);
    CHECK(magentaPixels >= 20);

    // Clean teardown
    vkDestroyCommandPool(dev, cp, nullptr);
    vkDestroyDescriptorPool(dev, dp, nullptr);
    vkDestroyBuffer(dev, rbBuf, nullptr); vkFreeMemory(dev, rbMem, nullptr);
    vkDestroyBuffer(dev, upBuf, nullptr); vkFreeMemory(dev, upMem, nullptr);
    vkDestroyBuffer(dev, ubo5, nullptr);  vkFreeMemory(dev, ubo5Mem, nullptr);
    vkDestroyBuffer(dev, ubo4, nullptr);  vkFreeMemory(dev, ubo4Mem, nullptr);
    vkDestroySampler(dev, sampler, nullptr);
    vkDestroyFramebuffer(dev, fbo, nullptr);
    vkDestroyImageView(dev, dstView, nullptr); vkDestroyImage(dev, dstImg, nullptr); vkFreeMemory(dev, dstMem, nullptr);
    vkDestroyImageView(dev, srcView, nullptr); vkDestroyImage(dev, srcImg, nullptr); vkFreeMemory(dev, srcMem, nullptr);
    vkDestroyPipeline(dev, pipe, nullptr);
    vkDestroyRenderPass(dev, rp, nullptr);
    vkDestroyPipelineLayout(dev, pl, nullptr);
    vkDestroyDescriptorSetLayout(dev, dsl, nullptr);
    vkDestroyShaderModule(dev, fsMod, nullptr);
    vkDestroyShaderModule(dev, vsMod, nullptr);
    vkDestroyDevice(dev, nullptr);
    vkDestroyInstance(inst, nullptr);
    unlink(leasePath);
    unlink(statusPath);

    std::printf("PASS: Phase 4 VK_LAYER_SF_vr_compositor fail-closed lease & shader verified on Vulkan hardware!\n");
    return 0;
}
