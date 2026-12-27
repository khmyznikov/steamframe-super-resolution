// Phase 0 Hardware Truth Probe A: Turnip Adreno 750 Attachment VRS Conformance
// Verifies Astra 6.3 B1/B2/B3 requirements directly on hardware:
//  1. Static default (KEEP/KEEP + attachment bit) ignores 2x2 attachment -> 1x1
//  2. Static injected ({1,1}, {KEEP, REPLACE}) with NO attachment -> 1x1
//  3. Static injected + all 1x1 (0x00), all 2x2 (0x05), all 4x4 (0x0A) -> exact gl_ShadingRateEXT
//  4. Mixed spatial map (1x1 fovea + 2x2 mid + 4x4 outer) across:
//       - Monolithic dynamic-rendering pipeline
//       - VK_EXT_graphics_pipeline_library (PreRaster + Fragment + Linked)
//       - GPL + VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT (DXVK Turnip path!)
//       - VK_KHR_maintenance5 VkPipelineCreateFlags2CreateInfoKHR
//       - 1600x900 partial final tile row (200x113 8x8 tiles)
//  5. Real GPU timestamp speedup on an ALU-heavy 1920x1080 fragment pass (1x1 vs 2x2 vs 4x4).

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <vulkan/vulkan.h>

#define VK_CHECK(expr)                                                                                  \
    do {                                                                                                \
        VkResult _r = (expr);                                                                           \
        if (_r != VK_SUCCESS) {                                                                         \
            std::fprintf(stderr, "VK_CHECK failed (%d) at %s:%d: %s\n", int(_r), __FILE__, __LINE__, #expr); \
            return 1;                                                                                   \
        }                                                                                               \
    } while (0)

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "FAIL at %s:%d: %s\n", __FILE__, __LINE__, msg);  \
            return 1;                                                              \
        }                                                                          \
    } while (0)

static bool compileGlsl(const char* stage, const char* src, std::vector<uint32_t>& spv) {
    char glslPath[128], spvPath[128], cmd[512];
    std::snprintf(glslPath, sizeof(glslPath), "/tmp/sf_vrs_probe_%d.%s", int(24680), stage);
    std::snprintf(spvPath, sizeof(spvPath), "/tmp/sf_vrs_probe_%d_%s.spv", int(24680), stage);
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
    if (sz <= 0 || (sz & 3) != 0) {
        std::fclose(sf);
        std::remove(spvPath);
        return false;
    }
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

int main() {
    const char* kVertGlsl = R"(#version 460
void main() {
    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(p * 2.0 - 1.0, 0.5, 1.0);
}
)";
    // Encodes gl_ShadingRateEXT directly into R channel; optional heavy ALU iterations via push constant
    const char* kFragGlsl = R"(#version 460
#extension GL_EXT_fragment_shading_rate : require
layout(push_constant) uniform Push { uint iters; } pc;
layout(location = 0) out vec4 outColor;
void main() {
    float acc = gl_FragCoord.x * 0.0001 + gl_FragCoord.y * 0.0001;
    for (uint i = 0u; i < pc.iters; ++i) {
        acc = sin(acc * 1.0003 + 0.1234) * cos(acc * 0.9997 + 0.4321) + acc * 0.5;
    }
    // Keep acc live without altering R channel when acc is bounded in [-2..2]
    float tiny = clamp(acc * 1e-9, 0.0, 0.001);
    outColor = vec4(float(gl_ShadingRateEXT) / 255.0, tiny, 0.25, 1.0);
}
)";

    std::vector<uint32_t> vertSpv, fragSpv;
    CHECK(compileGlsl("vert", kVertGlsl, vertSpv), "compile vertex GLSL");
    CHECK(compileGlsl("frag", kFragGlsl, fragSpv), "compile fragment GLSL with GL_EXT_fragment_shading_rate");

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "flat_vrs_probe", 1, "srl", 1, VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app, 0, nullptr, 0, nullptr};
    VkInstance instance = VK_NULL_HANDLE;
    VK_CHECK(vkCreateInstance(&ici, nullptr, &instance));

    uint32_t physCnt = 1;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VK_CHECK(vkEnumeratePhysicalDevices(instance, &physCnt, &phys));
    CHECK(phys != VK_NULL_HANDLE, "physical device");

    VkPhysicalDeviceProperties devProps{};
    vkGetPhysicalDeviceProperties(phys, &devProps);
    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(phys, &memProps);

    VkPhysicalDeviceFragmentShadingRatePropertiesKHR fsrProps{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_PROPERTIES_KHR};
    VkPhysicalDeviceProperties2 props2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &fsrProps};
    vkGetPhysicalDeviceProperties2(phys, &props2);

    auto pfnGetRates = reinterpret_cast<PFN_vkGetPhysicalDeviceFragmentShadingRatesKHR>(
        vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceFragmentShadingRatesKHR"));
    CHECK(pfnGetRates != nullptr, "vkGetPhysicalDeviceFragmentShadingRatesKHR");
    uint32_t rateCnt = 0;
    VK_CHECK(pfnGetRates(phys, &rateCnt, nullptr));
    std::vector<VkPhysicalDeviceFragmentShadingRateKHR> rates(rateCnt);
    for (auto& r : rates) r = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_KHR, nullptr};
    VK_CHECK(pfnGetRates(phys, &rateCnt, rates.data()));

    bool has2x2S1 = false, has4x4S1 = false;
    for (const auto& r : rates) {
        if ((r.sampleCounts & VK_SAMPLE_COUNT_1_BIT) && r.fragmentSize.width == 2 && r.fragmentSize.height == 2) has2x2S1 = true;
        if ((r.sampleCounts & VK_SAMPLE_COUNT_1_BIT) && r.fragmentSize.width == 4 && r.fragmentSize.height == 4) has4x4S1 = true;
    }
    CHECK(has2x2S1, "2x2 VRS supported for 1x sample count");
    CHECK(fsrProps.minFragmentShadingRateAttachmentTexelSize.width == 8 &&
              fsrProps.maxFragmentShadingRateAttachmentTexelSize.width == 8,
          "Turnip 8x8 attachment texel size");

    const char* devExts[] = {
        VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME,
        VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME,
        VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME,
        VK_KHR_MAINTENANCE_5_EXTENSION_NAME,
    };
    VkPhysicalDeviceMaintenance5FeaturesKHR m5Feat{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR, nullptr, VK_TRUE};
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gplFeat{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT, &m5Feat, VK_TRUE};
    VkPhysicalDeviceFragmentShadingRateFeaturesKHR fsrFeat{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR, &gplFeat,
        VK_TRUE, VK_FALSE, VK_TRUE};  // pipeline + attachment (NO primitive feature needed!)
    VkPhysicalDeviceVulkan13Features v13Feat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &fsrFeat};
    v13Feat.dynamicRendering = VK_TRUE;
    v13Feat.synchronization2 = VK_TRUE;

    float qPrio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &qPrio};
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &v13Feat, 0, 1, &qci, 0, nullptr, 4, devExts, nullptr};
    VkDevice dev = VK_NULL_HANDLE;
    VK_CHECK(vkCreateDevice(phys, &dci, nullptr, &dev));
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, 0, 0, &queue);

    // Helper to allocate optimal image + view
    struct ImgObj {
        VkImage img = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
    };
    auto createImg = [&](uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags usage, VkImageAspectFlags aspect, ImgObj& o) -> bool {
        VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = fmt;
        ci.extent = {w, h, 1};
        ci.mipLevels = 1;
        ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = usage;
        if (vkCreateImage(dev, &ci, nullptr, &o.img) != VK_SUCCESS) return false;
        VkMemoryRequirements mr{};
        vkGetImageMemoryRequirements(dev, o.img, &mr);
        uint32_t mt = findMemType(memProps, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
        if (vkAllocateMemory(dev, &ai, nullptr, &o.mem) != VK_SUCCESS) return false;
        vkBindImageMemory(dev, o.img, o.mem, 0);
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = o.img;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = fmt;
        vi.subresourceRange = {aspect, 0, 1, 0, 1};
        return vkCreateImageView(dev, &vi, nullptr, &o.view) == VK_SUCCESS;
    };

    ImgObj color1080, depth1080, rate1080, color900, depth900, rate900;
    CHECK(createImg(1920, 1080, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT, color1080), "color1080");
    CHECK(createImg(1920, 1080, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                    VK_IMAGE_ASPECT_DEPTH_BIT, depth1080), "depth1080");
    CHECK(createImg(240, 135, VK_FORMAT_R8_UINT,
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR,
                    VK_IMAGE_ASPECT_COLOR_BIT, rate1080), "rate1080");
    CHECK(createImg(1600, 900, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT, color900), "color900");
    CHECK(createImg(1600, 900, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                    VK_IMAGE_ASPECT_DEPTH_BIT, depth900), "depth900");
    CHECK(createImg(200, 113, VK_FORMAT_R8_UINT,
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR,
                    VK_IMAGE_ASPECT_COLOR_BIT, rate900), "rate900");

    // Host-coherent staging for rate map + readback buffer
    auto createBuf = [&](VkDeviceSize sz, VkBufferUsageFlags u, VkBuffer& b, VkDeviceMemory& m, void** ptr) -> bool {
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, sz, u, VK_SHARING_MODE_EXCLUSIVE};
        if (vkCreateBuffer(dev, &bci, nullptr, &b) != VK_SUCCESS) return false;
        VkMemoryRequirements mr{};
        vkGetBufferMemoryRequirements(dev, b, &mr);
        uint32_t mt = findMemType(memProps, mr.memoryTypeBits,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mr.size, mt};
        if (vkAllocateMemory(dev, &ai, nullptr, &m) != VK_SUCCESS) return false;
        vkBindBufferMemory(dev, b, m, 0);
        return vkMapMemory(dev, m, 0, sz, 0, ptr) == VK_SUCCESS;
    };

    VkBuffer stageBuf = VK_NULL_HANDLE, readBuf = VK_NULL_HANDLE;
    VkDeviceMemory stageMem = VK_NULL_HANDLE, readMem = VK_NULL_HANDLE;
    void *stagePtr = nullptr, *readPtr = nullptr;
    CHECK(createBuf(65536, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, stageBuf, stageMem, &stagePtr), "stageBuf");
    CHECK(createBuf(1920ull * 1080ull * 4ull, VK_BUFFER_USAGE_TRANSFER_DST_BIT, readBuf, readMem, &readPtr), "readBuf");

    VkShaderModule vsMod = VK_NULL_HANDLE, fsMod = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo vsci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, vertSpv.size() * 4, vertSpv.data()};
    VkShaderModuleCreateInfo fsci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, fragSpv.size() * 4, fragSpv.data()};
    VK_CHECK(vkCreateShaderModule(dev, &vsci, nullptr, &vsMod));
    VK_CHECK(vkCreateShaderModule(dev, &fsci, nullptr, &fsMod));

    VkPushConstantRange pcr{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(uint32_t)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 0, nullptr, 1, &pcr};
    VkPipelineLayout pipeLayout = VK_NULL_HANDLE;
    VK_CHECK(vkCreatePipelineLayout(dev, &plci, nullptr, &pipeLayout));

    VkFormat colorFmt = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfo prci{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, nullptr, 0, 1, &colorFmt,
                                       VK_FORMAT_D32_SFLOAT, VK_FORMAT_UNDEFINED};
    VkPipelineFragmentShadingRateStateCreateInfoKHR fsrInjected{
        VK_STRUCTURE_TYPE_PIPELINE_FRAGMENT_SHADING_RATE_STATE_CREATE_INFO_KHR, &prci,
        {1, 1}, {VK_FRAGMENT_SHADING_RATE_COMBINER_OP_KEEP_KHR, VK_FRAGMENT_SHADING_RATE_COMBINER_OP_REPLACE_KHR}};

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vsMod, "main"};
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fsMod, "main"};
    VkPipelineVertexInputStateCreateInfo vis{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ias{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0,
                                               VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
    VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1, nullptr};
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    dss.depthTestEnable = VK_TRUE;
    dss.depthWriteEnable = VK_TRUE;
    dss.depthCompareOp = VK_COMPARE_OP_ALWAYS;
    VkPipelineColorBlendAttachmentState cba{};
    cba.colorWriteMask = 0xFu;
    VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, nullptr, 0,
                                            VK_FALSE, VK_LOGIC_OP_COPY, 1, &cba};
    VkDynamicState dynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyns{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 2, dynStates};

    // 1. Default static KEEP/KEEP pipeline (with attachment bit)
    VkGraphicsPipelineCreateInfo gpDefault{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &prci,
                                           VK_PIPELINE_CREATE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR,
                                           2, stages, &vis, &ias, nullptr, &vps, &rs, &ms, &dss, &cbs, &dyns, pipeLayout};
    VkPipeline pipeDefault = VK_NULL_HANDLE;
    VK_CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpDefault, nullptr, &pipeDefault));

    // 2. Monolithic static {KEEP, REPLACE} pipeline
    VkGraphicsPipelineCreateInfo gpMono = gpDefault;
    gpMono.pNext = &fsrInjected;
    VkPipeline pipeMono = VK_NULL_HANDLE;
    VK_CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpMono, nullptr, &pipeMono));

    // 3. Maintenance5 flags2 pipeline (flags=0 on gpci, attachment bit in VkPipelineCreateFlags2CreateInfoKHR!)
    VkPipelineCreateFlags2CreateInfoKHR flags2Info{
        VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR, &fsrInjected,
        VK_PIPELINE_CREATE_2_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR};
    VkGraphicsPipelineCreateInfo gpM5 = gpDefault;
    gpM5.flags = 0;
    gpM5.pNext = &flags2Info;
    VkPipeline pipeM5 = VK_NULL_HANDLE;
    VK_CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpM5, nullptr, &pipeM5));

    // 4. Graphics Pipeline Library (VertexInput + PreRaster + Fragment + FragmentOutput -> Linked!)
    auto makeGplPart = [&](VkGraphicsPipelineLibraryFlagsEXT part, VkPipelineCreateFlags extraFlags,
                           const void* pNextChain, uint32_t nStg, const VkPipelineShaderStageCreateInfo* stg) -> VkPipeline {
        VkGraphicsPipelineLibraryCreateInfoEXT libCi{
            VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT, const_cast<void*>(pNextChain), part};
        VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &libCi,
                                        VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | extraFlags,
                                        nStg, stg,
                                        (part & VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT) ? &vis : nullptr,
                                        (part & VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT) ? &ias : nullptr,
                                        nullptr,
                                        (part & VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT) ? &vps : nullptr,
                                        (part & VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT) ? &rs : nullptr,
                                        (part & (VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT |
                                                 VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT)) ? &ms : nullptr,
                                        (part & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT) ? &dss : nullptr,
                                        (part & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT) ? &cbs : nullptr,
                                        &dyns, pipeLayout};
        VkPipeline out = VK_NULL_HANDLE;
        if (vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &ci, nullptr, &out) != VK_SUCCESS) return VK_NULL_HANDLE;
        return out;
    };

    VkPipeline gplVi = makeGplPart(VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT, 0, nullptr, 0, nullptr);
    VkPipeline gplPr = makeGplPart(VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, 0, &fsrInjected, 1, &stages[0]);
    VkPipeline gplFs = makeGplPart(VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT,
                                   VK_PIPELINE_CREATE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR, &fsrInjected, 1, &stages[1]);
    VkPipeline gplFo = makeGplPart(VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT,
                                   VK_PIPELINE_CREATE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR, &prci, 0, nullptr);
    CHECK(gplVi && gplPr && gplFs && gplFo, "create all 4 GPL subsets with static FSR state");

    VkPipeline libs[4] = {gplVi, gplPr, gplFs, gplFo};
    VkPipelineLibraryCreateInfoKHR linkCi{VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, nullptr, 4, libs};
    VkGraphicsPipelineCreateInfo gpLink{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &linkCi,
                                        VK_PIPELINE_CREATE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR};
    gpLink.layout = pipeLayout;
    VkPipeline pipeGpl = VK_NULL_HANDLE;
    VK_CHECK(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpLink, nullptr, &pipeGpl));

    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                 VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, 0};
    VK_CHECK(vkCreateCommandPool(dev, &cpci, nullptr, &pool));

    VkCommandBuffer cb = VK_NULL_HANDLE, secCb = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VK_CHECK(vkAllocateCommandBuffers(dev, &cbai, &cb));
    cbai.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
    VK_CHECK(vkAllocateCommandBuffers(dev, &cbai, &secCb));

    VkQueryPool qpool = VK_NULL_HANDLE;
    VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, 2, 0};
    VK_CHECK(vkCreateQueryPool(dev, &qpci, nullptr, &qpool));

    auto runCase = [&](VkPipeline pipe, bool attachRate, bool useSecondary, uint32_t w, uint32_t h,
                       ImgObj& col, ImgObj& dep, ImgObj& rate, uint32_t rateW, uint32_t rateH,
                       uint32_t aluIters, double* outGpuMs) -> bool {
        if (useSecondary) {
            vkResetCommandBuffer(secCb, 0);
            VkCommandBufferInheritanceRenderingInfo inhR{
                VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO, nullptr,
                0,
                0, 1, &colorFmt, VK_FORMAT_D32_SFLOAT, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT};
            VkCommandBufferInheritanceInfo inh{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, &inhR};
            VkCommandBufferBeginInfo sbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                         VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT |
                                             VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT,
                                         &inh};
            vkBeginCommandBuffer(secCb, &sbi);
            vkCmdBindPipeline(secCb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
            VkViewport vp{0, 0, float(w), float(h), 0.0f, 1.0f};
            VkRect2D sc{{0, 0}, {w, h}};
            vkCmdSetViewport(secCb, 0, 1, &vp);
            vkCmdSetScissor(secCb, 0, 1, &sc);
            vkCmdPushConstants(secCb, pipeLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4, &aluIters);
            vkCmdDraw(secCb, 3, 1, 0, 0);
            vkEndCommandBuffer(secCb);
        }

        vkResetCommandBuffer(cb, 0);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                    VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        vkBeginCommandBuffer(cb, &bi);
        vkCmdResetQueryPool(cb, qpool, 0, 2);

        // Transition color + depth + optional rate upload
        VkImageMemoryBarrier2 bars[3]{};
        uint32_t nBars = 2;
        bars[0] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr,
                   VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                   VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                   VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                   VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, col.img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        bars[1] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr,
                   VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                   VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                   VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                   VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, dep.img, {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}};
        if (attachRate) {
            bars[2] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr,
                       VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                       VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                       VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, rate.img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            nBars = 3;
        }
        VkDependencyInfo dep1{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, nBars, bars};
        vkCmdPipelineBarrier2(cb, &dep1);

        if (attachRate) {
            VkBufferImageCopy bic{};
            bic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            bic.imageExtent = {rateW, rateH, 1};
            vkCmdCopyBufferToImage(cb, stageBuf, rate.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);

            VkImageMemoryBarrier2 rbar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr,
                                       VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                       VK_PIPELINE_STAGE_2_FRAGMENT_SHADING_RATE_ATTACHMENT_BIT_KHR,
                                       VK_ACCESS_2_FRAGMENT_SHADING_RATE_ATTACHMENT_READ_BIT_KHR,
                                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                       VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR,
                                       VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                                       rate.img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            VkDependencyInfo depR{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 1, &rbar};
            vkCmdPipelineBarrier2(cb, &depR);
        }

        VkRenderingAttachmentInfo cai{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        cai.imageView = col.view;
        cai.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        cai.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        cai.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        cai.clearValue.color = {{0.0f, 0.0f, 0.0f, 1.0f}};

        VkRenderingAttachmentInfo dai{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        dai.imageView = dep.view;
        dai.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        dai.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        dai.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        dai.clearValue.depthStencil = {1.0f, 0};

        VkRenderingFragmentShadingRateAttachmentInfoKHR fsrAtt{
            VK_STRUCTURE_TYPE_RENDERING_FRAGMENT_SHADING_RATE_ATTACHMENT_INFO_KHR, nullptr,
            rate.view, VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR, {8, 8}};

        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.pNext = attachRate ? &fsrAtt : nullptr;
        ri.flags = useSecondary ? VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT : 0;
        ri.renderArea = {{0, 0}, {w, h}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &cai;
        ri.pDepthAttachment = &dai;

        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qpool, 0);
        vkCmdBeginRendering(cb, &ri);
        if (useSecondary) {
            vkCmdExecuteCommands(cb, 1, &secCb);
        } else {
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
            VkViewport vp{0, 0, float(w), float(h), 0.0f, 1.0f};
            VkRect2D sc{{0, 0}, {w, h}};
            vkCmdSetViewport(cb, 0, 1, &vp);
            vkCmdSetScissor(cb, 0, 1, &sc);
            vkCmdPushConstants(cb, pipeLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4, &aluIters);
            vkCmdDraw(cb, 3, 1, 0, 0);
        }
        vkCmdEndRendering(cb);
        vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qpool, 1);

        VkImageMemoryBarrier2 cbar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr,
                                   VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                                   VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                                   VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                                   col.img, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VkDependencyInfo depC{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 1, &cbar};
        vkCmdPipelineBarrier2(cb, &depC);

        VkBufferImageCopy rbic{};
        rbic.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        rbic.imageExtent = {w, h, 1};
        vkCmdCopyImageToBuffer(cb, col.img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readBuf, 1, &rbic);
        vkEndCommandBuffer(cb);

        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb};
        if (vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS) return false;
        vkQueueWaitIdle(queue);

        uint64_t ts[2] = {0, 0};
        vkGetQueryPoolResults(dev, qpool, 0, 2, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
        if (outGpuMs) *outGpuMs = double(ts[1] - ts[0]) * double(devProps.limits.timestampPeriod) * 1e-6;
        return true;
    };

    auto pxRateAt = [&](uint32_t w, uint32_t x, uint32_t y) -> uint8_t {
        const auto* px = static_cast<const uint8_t*>(readPtr);
        return px[(size_t(y) * w + x) * 4];
    };

    // GL_EXT_fragment_shading_rate gl_ShadingRateEXT bitmask values:
    // 1x1 = 0, 2x2 = (1|4) = 5, 4x4 = (2|8) = 10
    constexpr uint8_t kGlRate1x1 = 0;
    constexpr uint8_t kGlRate2x2 = 5;
    constexpr uint8_t kGlRate4x4 = 10;

    // Case 1: Default KEEP/KEEP ignores 2x2 attachment
    std::memset(stagePtr, 0x05, 240 * 135);
    CHECK(runCase(pipeDefault, true, false, 1920, 1080, color1080, depth1080, rate1080, 240, 135, 0, nullptr), "Case 1");
    CHECK(pxRateAt(1920, 960, 540) == kGlRate1x1, "Case 1 KEEP/KEEP must stay 1x1");

    // Case 2: Injected {KEEP, REPLACE} with NO attachment -> 1x1
    CHECK(runCase(pipeMono, false, false, 1920, 1080, color1080, depth1080, rate1080, 240, 135, 0, nullptr), "Case 2");
    CHECK(pxRateAt(1920, 960, 540) == kGlRate1x1, "Case 2 unattached must stay 1x1");

    // Case 3/4/5 + ALU timing: all 1x1 vs all 2x2 vs all 4x4 (warmup + 5-run median)
    auto benchUniform = [&](uint8_t vrsByte, uint8_t expectedGlRate, double& bestMs) -> bool {
        std::memset(stagePtr, vrsByte, 240 * 135);
        bestMs = 1e9;
        for (int i = 0; i < 5; ++i) {
            double ms = 0.0;
            if (!runCase(pipeMono, true, false, 1920, 1080, color1080, depth1080, rate1080, 240, 135, 256, &ms)) return false;
            if (i > 0 && ms < bestMs) bestMs = ms;
        }
        return pxRateAt(1920, 960, 540) == expectedGlRate;
    };

    double ms1x1 = 0.0, ms2x2 = 0.0, ms4x4 = 0.0;
    CHECK(benchUniform(0x00, kGlRate1x1, ms1x1), "Case 3 all 1x1");
    CHECK(benchUniform(0x05, kGlRate2x2, ms2x2), "Case 4 all 2x2");
    if (has4x4S1) {
        CHECK(benchUniform(0x0A, kGlRate4x4, ms4x4), "Case 5 all 4x4");
    }

    // Case 6: Spatial foveated map across Monolithic, M5 flags2, GPL, and GPL + Secondary CB!
    auto* map = static_cast<uint8_t*>(stagePtr);
    for (uint32_t ty = 0; ty < 135; ++ty) {
        for (uint32_t tx = 0; tx < 240; ++tx) {
            float dx = (float(tx) - 120.0f) / 36.0f;
            float dy = (float(ty) - 67.5f) / 36.0f;
            float r2 = dx * dx + dy * dy;
            map[ty * 240 + tx] = (r2 <= 1.0f) ? 0x00 : (r2 <= 3.0f ? 0x05 : (has4x4S1 ? 0x0A : 0x05));
        }
    }

    struct Variant {
        const char* name;
        VkPipeline pipe;
        bool secondary;
    } variants[] = {
        {"monolithic", pipeMono, false},
        {"maintenance5_flags2", pipeM5, false},
        {"gpl_linked", pipeGpl, false},
        {"gpl_secondary_cb", pipeGpl, true},
    };
    double msMixedGplSec = 0.0;
    for (const auto& v : variants) {
        double ms = 0.0;
        CHECK(runCase(v.pipe, true, v.secondary, 1920, 1080, color1080, depth1080, rate1080, 240, 135, 256, &ms), v.name);
        uint8_t cCenter = pxRateAt(1920, 960, 540);
        uint8_t cMid    = pxRateAt(1920, 960 + 45 * 8, 540);
        uint8_t cOuter  = pxRateAt(1920, 16, 16);
        CHECK(cCenter == kGlRate1x1, "fovea center must be 1x1");
        CHECK(cMid == kGlRate2x2, "mid-ring must be 2x2");
        CHECK(cOuter == (has4x4S1 ? kGlRate4x4 : kGlRate2x2), "outer corner must be 4x4/2x2");
        if (v.secondary) msMixedGplSec = ms;
    }

    // Case 7: 1600x900 partial final tile row (200x113 tiles = 1600x904 >= 1600x900)
    std::memset(stagePtr, 0x05, 200 * 113);
    static_cast<uint8_t*>(stagePtr)[112 * 200 + 199] = 0x00;  // bottom-right partial tile set to 1x1
    CHECK(runCase(pipeGpl, true, true, 1600, 900, color900, depth900, rate900, 200, 113, 0, nullptr), "1600x900 partial row");
    CHECK(pxRateAt(1600, 100, 100) == kGlRate2x2, "1600x900 body 2x2");
    CHECK(pxRateAt(1600, 1598, 899) == kGlRate1x1, "1600x900 bottom-right partial tile 1x1");

    std::printf(
        "{\"ok\":true,\"device\":\"%s\",\"texel\":[8,8],\"has_4x4\":%s,"
        "\"alu_1x1_ms\":%.3f,\"alu_2x2_ms\":%.3f,\"alu_4x4_ms\":%.3f,\"alu_mixed_gpl_sec_ms\":%.3f,"
        "\"speedup_2x2\":%.2f,\"speedup_4x4\":%.2f,\"speedup_mixed\":%.2f}\n",
        devProps.deviceName, has4x4S1 ? "true" : "false",
        ms1x1, ms2x2, ms4x4, msMixedGplSec,
        ms2x2 > 0.0 ? ms1x1 / ms2x2 : 0.0,
        ms4x4 > 0.0 ? ms1x1 / ms4x4 : 0.0,
        msMixedGplSec > 0.0 ? ms1x1 / msMixedGplSec : 0.0);

    vkDestroyDevice(dev, nullptr);
    vkDestroyInstance(instance, nullptr);
    return 0;
}
