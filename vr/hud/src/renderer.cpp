#include "renderer.h"

#include <algorithm>
#include <cstring>

#include "font.h"
#include "hud_ui_frag_spv.h"
#include "hud_ui_vert_spv.h"
#include "util.h"

namespace sfhud {

#define VK_CHECK(expr, what)                                              \
    do {                                                                  \
        VkResult _r = (expr);                                             \
        if (_r != VK_SUCCESS) {                                           \
            err = strfmt("%s failed (VkResult %d)", what, static_cast<int>(_r)); \
            return false;                                                 \
        }                                                                 \
    } while (0)

// ---------------------------------------------------------------------------------------------
// GpuContext

bool GpuContext::create(const std::vector<std::string>& instanceExts,
                        const std::function<VkPhysicalDevice(VkInstance)>& choosePhys,
                        const std::function<std::vector<std::string>(VkPhysicalDevice)>& deviceExts, std::string& err) {
    if (!vkLoadLibrary(err)) return false;

    uint32_t n = 0;
    vk.vkEnumerateInstanceExtensionProperties(nullptr, &n, nullptr);
    std::vector<VkExtensionProperties> avail(n);
    vk.vkEnumerateInstanceExtensionProperties(nullptr, &n, avail.data());
    std::vector<const char*> enabled;
    for (const std::string& e : instanceExts) {
        bool ok = std::any_of(avail.begin(), avail.end(), [&](const VkExtensionProperties& p) { return e == p.extensionName; });
        if (ok) enabled.push_back(e.c_str());
    }

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "sf_vr_hud";
    app.applicationVersion = 1;
    app.pEngineName = "sf_vr_hud";
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = static_cast<uint32_t>(enabled.size());
    ici.ppEnabledExtensionNames = enabled.data();
    VK_CHECK(vk.vkCreateInstance(&ici, nullptr, &instance), "vkCreateInstance");
    if (!vkLoadInstanceFns(instance, err)) return false;

    if (choosePhys) phys = choosePhys(instance);
    uint32_t pc = 0;
    vk.vkEnumeratePhysicalDevices(instance, &pc, nullptr);
    std::vector<VkPhysicalDevice> devs(pc);
    vk.vkEnumeratePhysicalDevices(instance, &pc, devs.data());
    if (devs.empty()) {
        err = "no Vulkan physical devices";
        return false;
    }
    if (phys == VK_NULL_HANDLE || std::find(devs.begin(), devs.end(), phys) == devs.end()) {
        phys = VK_NULL_HANDLE;
        for (int pass = 0; pass < 2 && phys == VK_NULL_HANDLE; ++pass) {
            for (VkPhysicalDevice d : devs) {
                VkPhysicalDeviceProperties props;
                vk.vkGetPhysicalDeviceProperties(d, &props);
                if (pass == 0 && props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) continue;
                phys = d;
                break;
            }
        }
    }
    VkPhysicalDeviceProperties props;
    vk.vkGetPhysicalDeviceProperties(phys, &props);
    deviceName = props.deviceName;

    uint32_t qn = 0;
    vk.vkGetPhysicalDeviceQueueFamilyProperties(phys, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qf(qn);
    vk.vkGetPhysicalDeviceQueueFamilyProperties(phys, &qn, qf.data());
    bool found = false;
    for (uint32_t i = 0; i < qn; ++i) {
        if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            queueFamily = i;
            found = true;
            break;
        }
    }
    if (!found) {
        err = "no graphics queue family";
        return false;
    }

    uint32_t dn = 0;
    vk.vkEnumerateDeviceExtensionProperties(phys, nullptr, &dn, nullptr);
    std::vector<VkExtensionProperties> davail(dn);
    vk.vkEnumerateDeviceExtensionProperties(phys, nullptr, &dn, davail.data());
    std::vector<std::string> wantDev = deviceExts ? deviceExts(phys) : std::vector<std::string>();
    std::vector<const char*> denabled;
    for (const std::string& e : wantDev) {
        bool ok = std::any_of(davail.begin(), davail.end(), [&](const VkExtensionProperties& p) { return e == p.extensionName; });
        if (ok) denabled.push_back(e.c_str());
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = queueFamily;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = static_cast<uint32_t>(denabled.size());
    dci.ppEnabledExtensionNames = denabled.data();
    VK_CHECK(vk.vkCreateDevice(phys, &dci, nullptr, &device), "vkCreateDevice");
    if (!vkLoadDeviceFns(device, err)) return false;
    vk.vkGetDeviceQueue(device, queueFamily, 0, &queue);
    return true;
}

void GpuContext::destroy() {
    if (device) {
        vk.vkDeviceWaitIdle(device);
        vk.vkDestroyDevice(device, nullptr);
        device = VK_NULL_HANDLE;
    }
    if (instance) {
        vk.vkDestroyInstance(instance, nullptr);
        instance = VK_NULL_HANDLE;
    }
}

// ---------------------------------------------------------------------------------------------
// UiRenderer

int UiRenderer::memoryType(uint32_t bits, VkMemoryPropertyFlags props) const {
    VkPhysicalDeviceMemoryProperties mp;
    vk.vkGetPhysicalDeviceMemoryProperties(gpu_->phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props) return static_cast<int>(i);
    return -1;
}

bool UiRenderer::createBuffer(VkDeviceSize size, VkBufferUsageFlags usage, Buffer& out, std::string& err) {
    VkDevice dev = gpu_->device;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VK_CHECK(vk.vkCreateBuffer(dev, &bci, nullptr, &out.buffer), "vkCreateBuffer");
    VkMemoryRequirements req;
    vk.vkGetBufferMemoryRequirements(dev, out.buffer, &req);
    int mt = memoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt < 0) {
        err = "no host-visible coherent memory type";
        return false;
    }
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = static_cast<uint32_t>(mt);
    VK_CHECK(vk.vkAllocateMemory(dev, &mai, nullptr, &out.memory), "vkAllocateMemory(buffer)");
    VK_CHECK(vk.vkBindBufferMemory(dev, out.buffer, out.memory, 0), "vkBindBufferMemory");
    VK_CHECK(vk.vkMapMemory(dev, out.memory, 0, VK_WHOLE_SIZE, 0, &out.mapped), "vkMapMemory");
    out.size = size;
    return true;
}

void UiRenderer::destroyBuffer(Buffer& b) {
    VkDevice dev = gpu_->device;
    if (b.mapped) vk.vkUnmapMemory(dev, b.memory);
    if (b.buffer) vk.vkDestroyBuffer(dev, b.buffer, nullptr);
    if (b.memory) vk.vkFreeMemory(dev, b.memory, nullptr);
    b = Buffer{};
}

bool UiRenderer::allocImageMemory(VkImage image, VkMemoryPropertyFlags props, VkDeviceMemory& mem, std::string& err) {
    VkMemoryRequirements req;
    vk.vkGetImageMemoryRequirements(gpu_->device, image, &req);
    int mt = memoryType(req.memoryTypeBits, props);
    if (mt < 0) mt = memoryType(req.memoryTypeBits, 0);
    if (mt < 0) {
        err = "no memory type for image";
        return false;
    }
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = static_cast<uint32_t>(mt);
    VK_CHECK(vk.vkAllocateMemory(gpu_->device, &mai, nullptr, &mem), "vkAllocateMemory(image)");
    VK_CHECK(vk.vkBindImageMemory(gpu_->device, image, mem, 0), "vkBindImageMemory");
    return true;
}

bool UiRenderer::submitAndWait(std::string& err) {
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd_;
    VK_CHECK(vk.vkResetFences(gpu_->device, 1, &fence_), "vkResetFences");
    VK_CHECK(vk.vkQueueSubmit(gpu_->queue, 1, &si, fence_), "vkQueueSubmit");
    VK_CHECK(vk.vkWaitForFences(gpu_->device, 1, &fence_, VK_TRUE, 2000000000ull), "vkWaitForFences");
    return true;
}

bool UiRenderer::uploadFontPixels(const FontAtlas& font, bool initialUndefined, std::string& err) {
    Buffer staging;
    if (!createBuffer(font.pixels().size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, staging, err)) return false;
    std::memcpy(staging.mapped, font.pixels().data(), font.pixels().size());

    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vk.vkResetCommandBuffer(cmd_, 0);
    vk.vkBeginCommandBuffer(cmd_, &bi);
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = fontImage_;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b.oldLayout = initialUndefined ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcAccessMask = initialUndefined ? 0 : VK_ACCESS_SHADER_READ_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vk.vkCmdPipelineBarrier(cmd_,
                            initialUndefined ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {static_cast<uint32_t>(font.width()), static_cast<uint32_t>(font.height()), 1};
    vk.vkCmdCopyBufferToImage(cmd_, staging.buffer, fontImage_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vk.vkCmdPipelineBarrier(cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr,
                            0, nullptr, 1, &b);
    vk.vkEndCommandBuffer(cmd_);
    bool ok = submitAndWait(err);
    destroyBuffer(staging);
    if (ok) uploadedFontRev_ = font.revision();
    return ok;
}

bool UiRenderer::uploadFont(const FontAtlas& font, std::string& err) {
    VkDevice dev = gpu_->device;
    font_ = &font;
    fontW_ = static_cast<uint32_t>(font.width());
    fontH_ = static_cast<uint32_t>(font.height());
    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R8_UNORM;
    ici.extent = {fontW_, fontH_, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VK_CHECK(vk.vkCreateImage(dev, &ici, nullptr, &fontImage_), "vkCreateImage(font)");
    if (!allocImageMemory(fontImage_, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, fontMemory_, err)) return false;
    if (!uploadFontPixels(font, /*initialUndefined=*/true, err)) return false;

    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = fontImage_;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = VK_FORMAT_R8_UNORM;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VK_CHECK(vk.vkCreateImageView(dev, &vci, nullptr, &fontView_), "vkCreateImageView(font)");

    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 0.0f;
    VK_CHECK(vk.vkCreateSampler(dev, &sci, nullptr, &sampler_), "vkCreateSampler");
    return true;
}

bool UiRenderer::createPipeline(std::string& err) {
    VkDevice dev = gpu_->device;
    VkDescriptorSetLayoutBinding binding{};
    binding.binding = 0;
    binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    binding.descriptorCount = 1;
    binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dl.bindingCount = 1;
    dl.pBindings = &binding;
    VK_CHECK(vk.vkCreateDescriptorSetLayout(dev, &dl, nullptr, &setLayout_), "vkCreateDescriptorSetLayout");

    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = 1;
    dpi.poolSizeCount = 1;
    dpi.pPoolSizes = &ps;
    VK_CHECK(vk.vkCreateDescriptorPool(dev, &dpi, nullptr, &descPool_), "vkCreateDescriptorPool");
    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dai.descriptorPool = descPool_;
    dai.descriptorSetCount = 1;
    dai.pSetLayouts = &setLayout_;
    VK_CHECK(vk.vkAllocateDescriptorSets(dev, &dai, &descSet_), "vkAllocateDescriptorSets");
    VkDescriptorImageInfo dii{sampler_, fontView_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = descSet_;
    w.dstBinding = 0;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &dii;
    vk.vkUpdateDescriptorSets(dev, 1, &w, 0, nullptr);

    VkPushConstantRange pcr{VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(float) * 2};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &setLayout_;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pcr;
    VK_CHECK(vk.vkCreatePipelineLayout(dev, &pli, nullptr, &pipelineLayout_), "vkCreatePipelineLayout");

    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = sizeof(kHudUiVertSpv);
    smi.pCode = kHudUiVertSpv;
    VK_CHECK(vk.vkCreateShaderModule(dev, &smi, nullptr, &vs), "vkCreateShaderModule(vert)");
    smi.codeSize = sizeof(kHudUiFragSpv);
    smi.pCode = kHudUiFragSpv;
    VK_CHECK(vk.vkCreateShaderModule(dev, &smi, nullptr, &fs), "vkCreateShaderModule(frag)");

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs;
    stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fs;
    stages[1].pName = "main";

    VkVertexInputBindingDescription vb{0, sizeof(DrawInstance), VK_VERTEX_INPUT_RATE_INSTANCE};
    VkVertexInputAttributeDescription attrs[6];
    for (uint32_t i = 0; i < 6; ++i) attrs[i] = {i, 0, VK_FORMAT_R32G32B32A32_SFLOAT, i * 16u};
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &vb;
    vi.vertexAttributeDescriptionCount = 6;
    vi.pVertexAttributeDescriptions = attrs;
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba{};
    cba.blendEnable = VK_TRUE;
    cba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
    cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    cba.colorBlendOp = VK_BLEND_OP_ADD;
    cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    cba.alphaBlendOp = VK_BLEND_OP_ADD;
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;
    VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;

    VkGraphicsPipelineCreateInfo gpi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gpi.stageCount = 2;
    gpi.pStages = stages;
    gpi.pVertexInputState = &vi;
    gpi.pInputAssemblyState = &ia;
    gpi.pViewportState = &vp;
    gpi.pRasterizationState = &rs;
    gpi.pMultisampleState = &ms;
    gpi.pColorBlendState = &cb;
    gpi.pDynamicState = &ds;
    gpi.layout = pipelineLayout_;
    gpi.renderPass = renderPass_;
    VkResult pr = vk.vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpi, nullptr, &pipeline_);
    vk.vkDestroyShaderModule(dev, vs, nullptr);
    vk.vkDestroyShaderModule(dev, fs, nullptr);
    VK_CHECK(pr, "vkCreateGraphicsPipelines");
    return true;
}

bool UiRenderer::init(GpuContext& gpu, uint32_t width, uint32_t height, const FontAtlas& font, std::string& err) {
    gpu_ = &gpu;
    width_ = width;
    height_ = height;
    VkDevice dev = gpu.device;

    VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpi.queueFamilyIndex = gpu.queueFamily;
    VK_CHECK(vk.vkCreateCommandPool(dev, &cpi, nullptr, &cmdPool_), "vkCreateCommandPool");
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = cmdPool_;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    VK_CHECK(vk.vkAllocateCommandBuffers(dev, &cai, &cmd_), "vkAllocateCommandBuffers");
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VK_CHECK(vk.vkCreateFence(dev, &fci, nullptr, &fence_), "vkCreateFence");

    VkAttachmentDescription att{};
    att.format = format();
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkSubpassDependency deps[2]{};
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = 1;
    rpi.pAttachments = &att;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &sub;
    rpi.dependencyCount = 2;
    rpi.pDependencies = deps;
    VK_CHECK(vk.vkCreateRenderPass(dev, &rpi, nullptr, &renderPass_), "vkCreateRenderPass");

    for (Target& t : targets_) {
        VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = format();
        ici.extent = {width, height, 1};
        ici.mipLevels = 1;
        ici.arrayLayers = 1;
        ici.samples = VK_SAMPLE_COUNT_1_BIT;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VK_CHECK(vk.vkCreateImage(dev, &ici, nullptr, &t.image), "vkCreateImage(target)");
        if (!allocImageMemory(t.image, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, t.memory, err)) return false;
        VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vci.image = t.image;
        vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vci.format = format();
        vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VK_CHECK(vk.vkCreateImageView(dev, &vci, nullptr, &t.view), "vkCreateImageView(target)");
        VkFramebufferCreateInfo fbi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fbi.renderPass = renderPass_;
        fbi.attachmentCount = 1;
        fbi.pAttachments = &t.view;
        fbi.width = width;
        fbi.height = height;
        fbi.layers = 1;
        VK_CHECK(vk.vkCreateFramebuffer(dev, &fbi, nullptr, &t.framebuffer), "vkCreateFramebuffer");
    }

    if (!uploadFont(font, err)) return false;
    if (!createPipeline(err)) return false;
    return createBuffer(sizeof(DrawInstance) * 8192, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, instances_, err);
}

bool UiRenderer::render(const DrawList& dl, Color clear, std::string& err) {
    if (font_ && font_->revision() != uploadedFontRev_ &&
        fontW_ == static_cast<uint32_t>(font_->width()) && fontH_ == static_cast<uint32_t>(font_->height())) {
        if (!uploadFontPixels(*font_, /*initialUndefined=*/false, err)) return false;
    }

    const auto& inst = dl.instances();
    VkDeviceSize need = sizeof(DrawInstance) * std::max<size_t>(inst.size(), 1);
    if (need > instances_.size) {
        destroyBuffer(instances_);
        if (!createBuffer(need * 2, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, instances_, err)) return false;
    }
    if (!inst.empty()) std::memcpy(instances_.mapped, inst.data(), sizeof(DrawInstance) * inst.size());

    current_ ^= 1;
    Target& t = targets_[current_];
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vk.vkResetCommandBuffer(cmd_, 0);
    vk.vkBeginCommandBuffer(cmd_, &bi);
    VkClearValue cv{};
    cv.color.float32[0] = clear.r;
    cv.color.float32[1] = clear.g;
    cv.color.float32[2] = clear.b;
    cv.color.float32[3] = clear.a;
    VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rbi.renderPass = renderPass_;
    rbi.framebuffer = t.framebuffer;
    rbi.renderArea = {{0, 0}, {width_, height_}};
    rbi.clearValueCount = 1;
    rbi.pClearValues = &cv;
    vk.vkCmdBeginRenderPass(cmd_, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    VkViewport vp{0, 0, static_cast<float>(width_), static_cast<float>(height_), 0, 1};
    VkRect2D sc{{0, 0}, {width_, height_}};
    vk.vkCmdSetViewport(cmd_, 0, 1, &vp);
    vk.vkCmdSetScissor(cmd_, 0, 1, &sc);
    if (!inst.empty()) {
        vk.vkCmdBindPipeline(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_);
        vk.vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout_, 0, 1, &descSet_, 0, nullptr);
        VkDeviceSize off = 0;
        vk.vkCmdBindVertexBuffers(cmd_, 0, 1, &instances_.buffer, &off);
        float viewport[2] = {static_cast<float>(width_), static_cast<float>(height_)};
        vk.vkCmdPushConstants(cmd_, pipelineLayout_, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(viewport), viewport);
        vk.vkCmdDraw(cmd_, 6, static_cast<uint32_t>(inst.size()), 0, 0);
    }
    vk.vkCmdEndRenderPass(cmd_);
    vk.vkEndCommandBuffer(cmd_);
    if (!submitAndWait(err)) return false;
    ++frames_;
    return true;
}

bool UiRenderer::readback(std::vector<uint8_t>& rgba, std::string& err) {
    VkDeviceSize size = static_cast<VkDeviceSize>(width_) * height_ * 4;
    Buffer buf;
    if (!createBuffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, buf, err)) return false;
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vk.vkResetCommandBuffer(cmd_, 0);
    vk.vkBeginCommandBuffer(cmd_, &bi);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {width_, height_, 1};
    vk.vkCmdCopyImageToBuffer(cmd_, targets_[current_].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf.buffer, 1, &copy);
    vk.vkEndCommandBuffer(cmd_);
    bool ok = submitAndWait(err);
    if (ok) {
        rgba.resize(static_cast<size_t>(size));
        std::memcpy(rgba.data(), buf.mapped, static_cast<size_t>(size));
    }
    destroyBuffer(buf);
    return ok;
}

void UiRenderer::destroy() {
    if (!gpu_ || !gpu_->device) return;
    VkDevice dev = gpu_->device;
    vk.vkDeviceWaitIdle(dev);
    destroyBuffer(instances_);
    if (pipeline_) vk.vkDestroyPipeline(dev, pipeline_, nullptr);
    if (pipelineLayout_) vk.vkDestroyPipelineLayout(dev, pipelineLayout_, nullptr);
    if (descPool_) vk.vkDestroyDescriptorPool(dev, descPool_, nullptr);
    if (setLayout_) vk.vkDestroyDescriptorSetLayout(dev, setLayout_, nullptr);
    if (sampler_) vk.vkDestroySampler(dev, sampler_, nullptr);
    if (fontView_) vk.vkDestroyImageView(dev, fontView_, nullptr);
    if (fontImage_) vk.vkDestroyImage(dev, fontImage_, nullptr);
    if (fontMemory_) vk.vkFreeMemory(dev, fontMemory_, nullptr);
    for (Target& t : targets_) {
        if (t.framebuffer) vk.vkDestroyFramebuffer(dev, t.framebuffer, nullptr);
        if (t.view) vk.vkDestroyImageView(dev, t.view, nullptr);
        if (t.image) vk.vkDestroyImage(dev, t.image, nullptr);
        if (t.memory) vk.vkFreeMemory(dev, t.memory, nullptr);
        t = Target{};
    }
    if (renderPass_) vk.vkDestroyRenderPass(dev, renderPass_, nullptr);
    if (fence_) vk.vkDestroyFence(dev, fence_, nullptr);
    if (cmdPool_) vk.vkDestroyCommandPool(dev, cmdPool_, nullptr);
    pipeline_ = VK_NULL_HANDLE;
    pipelineLayout_ = VK_NULL_HANDLE;
    descPool_ = VK_NULL_HANDLE;
    setLayout_ = VK_NULL_HANDLE;
    sampler_ = VK_NULL_HANDLE;
    fontView_ = VK_NULL_HANDLE;
    fontImage_ = VK_NULL_HANDLE;
    fontMemory_ = VK_NULL_HANDLE;
    renderPass_ = VK_NULL_HANDLE;
    fence_ = VK_NULL_HANDLE;
    cmdPool_ = VK_NULL_HANDLE;
}

// ---------------------------------------------------------------------------------------------
// PNG (stored-deflate zlib stream; no external zlib dependency)

namespace {
uint32_t crc32(const uint8_t* d, size_t n, uint32_t crc = 0) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        init = true;
    }
    crc = ~crc;
    for (size_t i = 0; i < n; ++i) crc = table[(crc ^ d[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}
void be32(std::string& s, uint32_t v) {
    s += static_cast<char>(v >> 24);
    s += static_cast<char>(v >> 16);
    s += static_cast<char>(v >> 8);
    s += static_cast<char>(v);
}
void chunk(std::string& out, const char* type, const std::string& data) {
    be32(out, static_cast<uint32_t>(data.size()));
    std::string td = std::string(type, 4) + data;
    out += td;
    be32(out, crc32(reinterpret_cast<const uint8_t*>(td.data()), td.size()));
}
}  // namespace

std::string encodePng(uint32_t width, uint32_t height, const std::vector<uint8_t>& rgba) {
    std::string raw;
    raw.reserve(static_cast<size_t>(height) * (width * 4 + 1));
    for (uint32_t y = 0; y < height; ++y) {
        raw += '\0';
        raw.append(reinterpret_cast<const char*>(&rgba[static_cast<size_t>(y) * width * 4]), width * 4);
    }
    std::string z;
    z += static_cast<char>(0x78);
    z += static_cast<char>(0x01);
    uint32_t a = 1, b = 0;
    for (unsigned char c : raw) {
        a = (a + c) % 65521u;
        b = (b + a) % 65521u;
    }
    size_t pos = 0;
    do {
        size_t len = std::min<size_t>(65535, raw.size() - pos);
        bool last = pos + len >= raw.size();
        z += static_cast<char>(last ? 1 : 0);
        z += static_cast<char>(len & 0xFF);
        z += static_cast<char>(len >> 8);
        z += static_cast<char>(~len & 0xFF);
        z += static_cast<char>((~len >> 8) & 0xFF);
        z.append(raw, pos, len);
        pos += len;
    } while (pos < raw.size());
    be32(z, (b << 16) | a);

    std::string png("\x89PNG\r\n\x1a\n", 8);
    std::string ihdr;
    be32(ihdr, width);
    be32(ihdr, height);
    ihdr += static_cast<char>(8);  // bit depth
    ihdr += static_cast<char>(6);  // RGBA
    ihdr += std::string(3, '\0');
    chunk(png, "IHDR", ihdr);
    chunk(png, "IDAT", z);
    chunk(png, "IEND", std::string());
    return png;
}

bool writePng(const std::string& path, uint32_t width, uint32_t height, const std::vector<uint8_t>& rgba,
              std::string* err) {
    if (rgba.size() < static_cast<size_t>(width) * height * 4) {
        if (err) *err = "pixel buffer too small";
        return false;
    }
    return writeFileAtomic(path, encodePng(width, height, rgba), 0644, err);
}

}  // namespace sfhud
