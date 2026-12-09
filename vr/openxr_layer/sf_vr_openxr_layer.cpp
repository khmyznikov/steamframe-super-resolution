/* Steam Frame Zero-Copy Hexagon v75 CDSP OpenXR Upscaling API Layer.
 *
 * Intercepts OpenXR stereo projection views:
 *   1. xrEnumerateViewConfigurationViews: scales recommended eye size by 0.5x (e.g. 1728 -> 864)
 *   2. xrGetVulkanDeviceExtensionsKHR / xrCreateVulkanDeviceKHR: enables external_memory_dma_buf
 *   3. xrCreateSession: imports @dsp_service 32 MiB udmabuf from sf_vr_cdspd (0 CPU copy)
 *   4. xrCreateSwapchain: pairs game 864x864 VkImages with compositor 1728x1728 XrSwapchain
 *   5. xrEndFrame: runs Adreno pack_eye_s2d4_u8 -> CDSP vr_s2d_u8 -> Adreno unpack_eye_foveated_u8
 *      with automatic 0-drop GPU Catmull-Rom fallback on CDSP BUSY (passthrough coexistence).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "../include/openxr_min.h"
#include "../include/sf_vr_proto.h"
#include "pack_eye_s2d4_u8_spv.h"
#include "unpack_eye_foveated_u8_spv.h"

#include <algorithm>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

namespace {

static double nowMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec * 1e-6;
}

struct PushPack {
    int32_t roiX;
    int32_t roiY;
    int32_t mw;
    int32_t mhIn;
    int32_t bpr;
    int32_t srcW;
    int32_t srcH;
};

struct PushUnpack {
    int32_t inW;
    int32_t inH;
    int32_t outW;
    int32_t outH;
    int32_t roiOutX;
    int32_t roiOutY;
    int32_t roiOutW;
    int32_t roiOutH;
    int32_t bpr;
    int32_t npuActive;
    int32_t featherPx;
    int32_t stripOnly;
};

struct InstanceData {
    XrInstance                              instance = nullptr;
    PFN_xrGetInstanceProcAddr               nextGetProcAddr = nullptr;
    PFN_xrDestroyInstance                   nextDestroyInstance = nullptr;
    PFN_xrEnumerateViewConfigurationViews   nextEnumViews = nullptr;
    PFN_xrGetVulkanDeviceExtensionsKHR      nextGetVkDevExts = nullptr;
    PFN_xrCreateVulkanDeviceKHR             nextCreateVkDev = nullptr;
    PFN_xrCreateSession                     nextCreateSession = nullptr;
    PFN_xrDestroySession                    nextDestroySession = nullptr;
    PFN_xrCreateSwapchain                   nextCreateSwapchain = nullptr;
    PFN_xrDestroySwapchain                  nextDestroySwapchain = nullptr;
    PFN_xrEnumerateSwapchainImages          nextEnumSwapchainImages = nullptr;
    PFN_xrAcquireSwapchainImage             nextAcquireSwapchainImage = nullptr;
    PFN_xrWaitSwapchainImage                nextWaitSwapchainImage = nullptr;
    PFN_xrReleaseSwapchainImage             nextReleaseSwapchainImage = nullptr;
    PFN_xrEndFrame                          nextEndFrame = nullptr;
};

struct SessionData {
    XrSession                session = nullptr;
    XrInstance               instance = nullptr;
    VkInstance               vkInstance = VK_NULL_HANDLE;
    VkPhysicalDevice         vkPhys = VK_NULL_HANDLE;
    VkDevice                 vkDevice = VK_NULL_HANDLE;
    uint32_t                 queueFamily = 0;
    VkQueue                  vkQueue = VK_NULL_HANDLE;

    // Daemon IPC + imported @dsp_service 32 MiB udmabuf
    int                      daemonSock = -1;
    int                      dmabufFd = -1;
    uint32_t                 ioBase = 0;
    uint32_t                 ioBytes = 0;
    uint32_t                 inOffset = 0;
    uint32_t                 outOffset = 0;
    bool                     npuReady = false;
    bool                     fullEyeMode = false;
    int32_t                  foveatedRoiLowPx = 512;

    VkDeviceMemory           importedMem = VK_NULL_HANDLE;
    VkBuffer                 bufIn = VK_NULL_HANDLE;
    VkBuffer                 bufOut = VK_NULL_HANDLE;
    VkSampler                linearSampler = VK_NULL_HANDLE;
    VkShaderModule           modPack = VK_NULL_HANDLE;
    VkShaderModule           modUnpack = VK_NULL_HANDLE;
    VkDescriptorSetLayout    dslPack = VK_NULL_HANDLE;
    VkDescriptorSetLayout    dslUnpack = VK_NULL_HANDLE;
    VkPipelineLayout         plPack = VK_NULL_HANDLE;
    VkPipelineLayout         plUnpack = VK_NULL_HANDLE;
    VkPipeline               pipePack = VK_NULL_HANDLE;
    VkPipeline               pipeUnpack = VK_NULL_HANDLE;
    VkDescriptorPool         descPool = VK_NULL_HANDLE;
    VkCommandPool            cmdPool = VK_NULL_HANDLE;
    VkCommandBuffer          cmdBuf = VK_NULL_HANDLE;
};

struct SwapchainData {
    XrSwapchain              appHandle = nullptr;
    XrSwapchain              compSwapchain = nullptr;
    XrSession                session = nullptr;
    bool                     upscaled = false;
    uint32_t                 lowW = 0;
    uint32_t                 lowH = 0;
    uint32_t                 outW = 0;
    uint32_t                 outH = 0;
    VkFormat                 vkFormat = VK_FORMAT_R8G8B8A8_UNORM;
    uint32_t                 lastReleasedIdx = 0;

    std::vector<VkImage>         lowImages;
    std::vector<VkDeviceMemory>  lowMems;
    std::vector<VkImageView>     lowViews;
    std::vector<VkImage>         compImages;
    std::vector<VkImageView>     compViews;
    std::vector<VkDescriptorSet> dsPack;   // per lowImage
    std::vector<VkDescriptorSet> dsUnpack; // [lowIdx * compCount + compIdx]
};

static std::mutex gMutex;
static std::unordered_map<uint64_t, InstanceData>  gInstances;
static std::unordered_map<uint64_t, SessionData>   gSessions;
static std::unordered_map<uint64_t, SwapchainData> gSwapchains;
static uint64_t gNextSwapchainId = 0x5346535700000001ULL;
static SfVrLayerStats gStats = {};

static uint64_t hKey(const void* h) {
    return reinterpret_cast<uint64_t>(h);
}

static bool recvExact(int fd, void* dst, size_t n) {
    uint8_t* p = static_cast<uint8_t*>(dst);
    size_t got = 0;
    while (got < n) {
        ssize_t r = recv(fd, p + got, n - got, 0);
        if (r <= 0) return false;
        got += static_cast<size_t>(r);
    }
    return true;
}

static bool sendExact(int fd, const void* src, size_t n) {
    const uint8_t* p = static_cast<const uint8_t*>(src);
    size_t sent = 0;
    while (sent < n) {
        ssize_t w = send(fd, p + sent, n - sent, MSG_NOSIGNAL);
        if (w <= 0) return false;
        sent += static_cast<size_t>(w);
    }
    return true;
}

static bool connectDaemonAndHandshake(SessionData& sd) {
    const char* sockEnv = getenv("SF_VR_DAEMON_SOCK");
    const char* sockPath = (sockEnv && sockEnv[0]) ? sockEnv : SF_VR_DEFAULT_SOCK;

    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return false;

    struct timeval tv = {1, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, sockPath, sizeof(addr.sun_path) - 1);
    if (connect(s, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        close(s);
        return false;
    }

    SfVrReq req = {};
    req.magic = SF_VR_PROTO_MAGIC;
    req.op = SF_VR_OP_HELLO;
    if (!sendExact(s, &req, sizeof(req))) {
        close(s);
        return false;
    }

    SfVrResp resp = {};
    char cmsgBuf[CMSG_SPACE(sizeof(int))] = {};
    struct iovec iov = {&resp, sizeof(resp)};
    struct msghdr msg = {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsgBuf;
    msg.msg_controllen = sizeof(cmsgBuf);

    ssize_t n = recvmsg(s, &msg, MSG_CMSG_CLOEXEC);
    if (n != static_cast<ssize_t>(sizeof(resp)) || resp.magic != SF_VR_PROTO_MAGIC ||
        resp.status != SF_VR_STATUS_OK || resp.u0 != SF_VR_PROTO_VERSION) {
        close(s);
        return false;
    }

    int recvFd = -1;
    for (struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS &&
            cmsg->cmsg_len >= CMSG_LEN(sizeof(int))) {
            std::memcpy(&recvFd, CMSG_DATA(cmsg), sizeof(int));
            break;
        }
    }
    if (recvFd < 0 || resp.io_bytes < 0x5A0000u) {
        if (recvFd >= 0) close(recvFd);
        close(s);
        return false;
    }

    sd.daemonSock = s;
    sd.dmabufFd = recvFd;
    sd.ioBase = resp.io_base;
    sd.ioBytes = resp.io_bytes;
    sd.inOffset = resp.io_base;
    sd.outOffset = resp.io_base + 0x130000u; // 1.1875 MiB input + 4.4375 MiB output = 5.625 MiB
    return true;
}

static uint32_t findMemoryType(VkPhysicalDevice phys, uint32_t typeBits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties props = {};
    vkGetPhysicalDeviceMemoryProperties(phys, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; i++) {
        if ((typeBits & (1u << i)) && (props.memoryTypes[i].propertyFlags & want) == want) {
            return i;
        }
    }
    for (uint32_t i = 0; i < props.memoryTypeCount; i++) {
        if (typeBits & (1u << i)) return i;
    }
    return UINT32_MAX;
}

static bool initVulkanPipelines(SessionData& sd) {
    const char* modeEnv = getenv("SF_VR_MODE");
    sd.fullEyeMode = (modeEnv && std::strcmp(modeEnv, "fulleye") == 0);
    if (const char* roiEnv = getenv("SF_VR_ROI_SIZE"); roiEnv && std::atoi(roiEnv) >= 128) {
        sd.foveatedRoiLowPx = (std::atoi(roiEnv) / 4) * 4;
    }

    // 1. Sampler + Shader modules + Compute pipelines (created even if daemon is offline for GPU fallback!)
    VkSamplerCreateInfo sampCi = {};
    sampCi.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sampCi.magFilter = VK_FILTER_LINEAR;
    sampCi.minFilter = VK_FILTER_LINEAR;
    sampCi.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampCi.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampCi.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(sd.vkDevice, &sampCi, nullptr, &sd.linearSampler) != VK_SUCCESS) return false;

    VkShaderModuleCreateInfo smPack = {};
    smPack.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smPack.codeSize = sizeof(kPackEyeSpv);
    smPack.pCode = kPackEyeSpv;
    if (vkCreateShaderModule(sd.vkDevice, &smPack, nullptr, &sd.modPack) != VK_SUCCESS) return false;

    VkShaderModuleCreateInfo smUnpack = {};
    smUnpack.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smUnpack.codeSize = sizeof(kUnpackEyeSpv);
    smUnpack.pCode = kUnpackEyeSpv;
    if (vkCreateShaderModule(sd.vkDevice, &smUnpack, nullptr, &sd.modUnpack) != VK_SUCCESS) return false;

    VkDescriptorSetLayoutBinding packBindings[2] = {};
    packBindings[0] = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    packBindings[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo dslPackCi = {};
    dslPackCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslPackCi.bindingCount = 2;
    dslPackCi.pBindings = packBindings;
    if (vkCreateDescriptorSetLayout(sd.vkDevice, &dslPackCi, nullptr, &sd.dslPack) != VK_SUCCESS) return false;

    VkDescriptorSetLayoutBinding unpackBindings[3] = {};
    unpackBindings[0] = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    unpackBindings[1] = {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    unpackBindings[2] = {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo dslUnpackCi = {};
    dslUnpackCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslUnpackCi.bindingCount = 3;
    dslUnpackCi.pBindings = unpackBindings;
    if (vkCreateDescriptorSetLayout(sd.vkDevice, &dslUnpackCi, nullptr, &sd.dslUnpack) != VK_SUCCESS) return false;

    VkPushConstantRange pcrPack = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PushPack)};
    VkPipelineLayoutCreateInfo plPackCi = {};
    plPackCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plPackCi.setLayoutCount = 1;
    plPackCi.pSetLayouts = &sd.dslPack;
    plPackCi.pushConstantRangeCount = 1;
    plPackCi.pPushConstantRanges = &pcrPack;
    if (vkCreatePipelineLayout(sd.vkDevice, &plPackCi, nullptr, &sd.plPack) != VK_SUCCESS) return false;

    VkPushConstantRange pcrUnpack = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PushUnpack)};
    VkPipelineLayoutCreateInfo plUnpackCi = {};
    plUnpackCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plUnpackCi.setLayoutCount = 1;
    plUnpackCi.pSetLayouts = &sd.dslUnpack;
    plUnpackCi.pushConstantRangeCount = 1;
    plUnpackCi.pPushConstantRanges = &pcrUnpack;
    if (vkCreatePipelineLayout(sd.vkDevice, &plUnpackCi, nullptr, &sd.plUnpack) != VK_SUCCESS) return false;

    VkComputePipelineCreateInfo cpPack = {};
    cpPack.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpPack.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpPack.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpPack.stage.module = sd.modPack;
    cpPack.stage.pName = "main";
    cpPack.layout = sd.plPack;
    if (vkCreateComputePipelines(sd.vkDevice, VK_NULL_HANDLE, 1, &cpPack, nullptr, &sd.pipePack) != VK_SUCCESS) return false;

    VkComputePipelineCreateInfo cpUnpack = {};
    cpUnpack.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpUnpack.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpUnpack.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpUnpack.stage.module = sd.modUnpack;
    cpUnpack.stage.pName = "main";
    cpUnpack.layout = sd.plUnpack;
    if (vkCreateComputePipelines(sd.vkDevice, VK_NULL_HANDLE, 1, &cpUnpack, nullptr, &sd.pipeUnpack) != VK_SUCCESS) return false;

    VkDescriptorPoolSize poolSizes[3] = {
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 128},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 128},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 128},
    };
    VkDescriptorPoolCreateInfo dpCi = {};
    dpCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpCi.maxSets = 128;
    dpCi.poolSizeCount = 3;
    dpCi.pPoolSizes = poolSizes;
    if (vkCreateDescriptorPool(sd.vkDevice, &dpCi, nullptr, &sd.descPool) != VK_SUCCESS) return false;

    VkCommandPoolCreateInfo cmdPoolCi = {};
    cmdPoolCi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cmdPoolCi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cmdPoolCi.queueFamilyIndex = sd.queueFamily;
    if (vkCreateCommandPool(sd.vkDevice, &cmdPoolCi, nullptr, &sd.cmdPool) != VK_SUCCESS) return false;

    VkCommandBufferAllocateInfo cbAi = {};
    cbAi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbAi.commandPool = sd.cmdPool;
    cbAi.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbAi.commandBufferCount = 1;
    if (vkAllocateCommandBuffers(sd.vkDevice, &cbAi, &sd.cmdBuf) != VK_SUCCESS) return false;

    // 2. Connect to sf_vr_cdspd & import @dsp_service 32 MiB udmabuf zero-copy (or allocate dummy fallback buffers)
    if (connectDaemonAndHandshake(sd)) {
        auto pfnGetFdProps = reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(
            vkGetDeviceProcAddr(sd.vkDevice, "vkGetMemoryFdPropertiesKHR"));
        if (pfnGetFdProps) {
            VkMemoryFdPropertiesKHR fdProps = {};
            fdProps.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
            if (pfnGetFdProps(sd.vkDevice, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, sd.dmabufFd, &fdProps) == VK_SUCCESS) {
                VkExternalMemoryBufferCreateInfo extBuf = {};
                extBuf.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
                extBuf.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

                VkBufferCreateInfo bInCi = {};
                bInCi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
                bInCi.pNext = &extBuf;
                bInCi.size = 0x130000u;
                bInCi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;

                VkBufferCreateInfo bOutCi = bInCi;
                bOutCi.size = 0x470000u;

                if (vkCreateBuffer(sd.vkDevice, &bInCi, nullptr, &sd.bufIn) == VK_SUCCESS &&
                    vkCreateBuffer(sd.vkDevice, &bOutCi, nullptr, &sd.bufOut) == VK_SUCCESS) {
                    VkMemoryRequirements reqs = {};
                    vkGetBufferMemoryRequirements(sd.vkDevice, sd.bufIn, &reqs);
                    uint32_t memType = findMemoryType(
                        sd.vkPhys, fdProps.memoryTypeBits & reqs.memoryTypeBits,
                        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
                    int dupFd = dup(sd.dmabufFd);
                    if (dupFd >= 0 && memType != UINT32_MAX) {
                        VkImportMemoryFdInfoKHR imp = {};
                        imp.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
                        imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
                        imp.fd = dupFd;

                        VkMemoryAllocateInfo mai = {};
                        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
                        mai.pNext = &imp;
                        mai.allocationSize = 0x2000000u;
                        mai.memoryTypeIndex = memType;
                        if (vkAllocateMemory(sd.vkDevice, &mai, nullptr, &sd.importedMem) == VK_SUCCESS) {
                            if (vkBindBufferMemory(sd.vkDevice, sd.bufIn, sd.importedMem, sd.inOffset) == VK_SUCCESS &&
                                vkBindBufferMemory(sd.vkDevice, sd.bufOut, sd.importedMem, sd.outOffset) == VK_SUCCESS) {
                                sd.npuReady = true;
                            }
                        } else {
                            close(dupFd);
                        }
                    } else if (dupFd >= 0) {
                        close(dupFd);
                    }
                }
            }
        }
    }

    // If daemon was offline, allocate tiny dummy buffers so descriptor bindings stay valid during GPU fallback.
    if (!sd.npuReady) {
        if (sd.bufIn)  { vkDestroyBuffer(sd.vkDevice, sd.bufIn, nullptr);  sd.bufIn = VK_NULL_HANDLE; }
        if (sd.bufOut) { vkDestroyBuffer(sd.vkDevice, sd.bufOut, nullptr); sd.bufOut = VK_NULL_HANDLE; }
        VkBufferCreateInfo dummyCi = {};
        dummyCi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        dummyCi.size = 4096;
        dummyCi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        if (vkCreateBuffer(sd.vkDevice, &dummyCi, nullptr, &sd.bufIn) != VK_SUCCESS ||
            vkCreateBuffer(sd.vkDevice, &dummyCi, nullptr, &sd.bufOut) != VK_SUCCESS) return false;
        VkMemoryRequirements reqs = {};
        vkGetBufferMemoryRequirements(sd.vkDevice, sd.bufIn, &reqs);
        uint32_t mt = findMemoryType(sd.vkPhys, reqs.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, reqs.size * 2, mt};
        if (vkAllocateMemory(sd.vkDevice, &mai, nullptr, &sd.importedMem) != VK_SUCCESS) return false;
        vkBindBufferMemory(sd.vkDevice, sd.bufIn, sd.importedMem, 0);
        vkBindBufferMemory(sd.vkDevice, sd.bufOut, sd.importedMem, reqs.size);
    }
    return true;
}

static void recordAndSubmitPack(SessionData& sd, VkImage lowImg, VkDescriptorSet ds, const PushPack& pc) {
    vkResetCommandBuffer(sd.cmdBuf, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    vkBeginCommandBuffer(sd.cmdBuf, &bi);

    VkImageMemoryBarrier toRead = {};
    toRead.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    toRead.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    toRead.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    toRead.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toRead.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toRead.image = lowImg;
    toRead.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(sd.cmdBuf, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &toRead);

    vkCmdBindPipeline(sd.cmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, sd.pipePack);
    vkCmdBindDescriptorSets(sd.cmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, sd.plPack, 0, 1, &ds, 0, nullptr);
    vkCmdPushConstants(sd.cmdBuf, sd.plPack, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    uint32_t gx = static_cast<uint32_t>(pc.bpr);
    uint32_t gy = static_cast<uint32_t>((pc.mhIn + 3) / 4);
    vkCmdDispatch(sd.cmdBuf, gx, gy, 1);

    VkMemoryBarrier mb = {};
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_READ_BIT;
    vkCmdPipelineBarrier(sd.cmdBuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 1, &mb, 0, nullptr, 0, nullptr);
    vkEndCommandBuffer(sd.cmdBuf);

    VkSubmitInfo si = {};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &sd.cmdBuf;
    vkQueueSubmit(sd.vkQueue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(sd.vkQueue);
}

static void recordAndSubmitUnpack(
    SessionData& sd, VkImage lowImg, VkImage compImg, VkDescriptorSet ds,
    const PushUnpack& pc, bool transitionCompToGeneral, bool restoreLayouts
) {
    vkResetCommandBuffer(sd.cmdBuf, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    vkBeginCommandBuffer(sd.cmdBuf, &bi);

    if (transitionCompToGeneral) {
        VkImageMemoryBarrier toGen = {};
        toGen.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toGen.srcAccessMask = 0;
        toGen.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        toGen.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        toGen.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        toGen.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toGen.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toGen.image = compImg;
        toGen.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(sd.cmdBuf, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &toGen);
    }

    if (!pc.npuActive) {
        VkImageMemoryBarrier lowToRead = {};
        lowToRead.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        lowToRead.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        lowToRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        lowToRead.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        lowToRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        lowToRead.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        lowToRead.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        lowToRead.image = lowImg;
        lowToRead.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(sd.cmdBuf, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &lowToRead);
    }

    vkCmdBindPipeline(sd.cmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, sd.pipeUnpack);
    vkCmdBindDescriptorSets(sd.cmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, sd.plUnpack, 0, 1, &ds, 0, nullptr);
    vkCmdPushConstants(sd.cmdBuf, sd.plUnpack, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    uint32_t dispW = static_cast<uint32_t>((pc.outW + 15) / 16);
    uint32_t dispH = static_cast<uint32_t>(((pc.stripOnly ? pc.roiOutH : pc.outH) + 7) / 8);
    vkCmdDispatch(sd.cmdBuf, dispW, dispH, 1);

    if (restoreLayouts) {
        VkImageMemoryBarrier post[2] = {};
        post[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        post[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
        post[0].dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        post[0].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        post[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        post[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        post[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        post[0].image = lowImg;
        post[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

        post[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        post[1].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        post[1].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
        post[1].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        post[1].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        post[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        post[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        post[1].image = compImg;
        post[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

        vkCmdPipelineBarrier(sd.cmdBuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0, 0, nullptr, 0, nullptr, 2, post);
    }
    vkEndCommandBuffer(sd.cmdBuf);

    VkSubmitInfo si = {};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &sd.cmdBuf;
    vkQueueSubmit(sd.vkQueue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(sd.vkQueue);
}

static bool runDaemonStrip(SessionData& sd, uint32_t mw, uint32_t mhIn, uint32_t yKeep0, uint32_t mhOut) {
    if (!sd.npuReady || sd.daemonSock < 0) return false;
    SfVrReq req = {
        SF_VR_PROTO_MAGIC, SF_VR_OP_RUN_STRIP,
        mw, mhIn, yKeep0, mhOut, sd.inOffset, sd.outOffset
    };
    SfVrResp resp = {};
    if (!sendExact(sd.daemonSock, &req, sizeof(req)) || !recvExact(sd.daemonSock, &resp, sizeof(resp))) {
        sd.npuReady = false;
        return false;
    }
    return resp.magic == SF_VR_PROTO_MAGIC && resp.status == SF_VR_STATUS_OK;
}

static void upscaleOneEye(
    const InstanceData& id, SessionData& sd, SwapchainData& sc,
    double& packMsAcc, double& cdspMsAcc, double& unpackMsAcc, bool& usedNpu
) {
    uint32_t compIdx = 0;
    XrSwapchainImageAcquireInfo acqInfo = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO, nullptr};
    XrSwapchainImageWaitInfo waitInfo = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
    XrSwapchainImageReleaseInfo relInfo = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO, nullptr};
    id.nextAcquireSwapchainImage(sc.compSwapchain, &acqInfo, &compIdx);
    id.nextWaitSwapchainImage(sc.compSwapchain, &waitInfo);

    uint32_t lowIdx = sc.lastReleasedIdx;
    VkImage lowImg = sc.lowImages[lowIdx];
    VkImage compImg = sc.compImages[compIdx];
    VkDescriptorSet dsPack = sc.dsPack[lowIdx];
    VkDescriptorSet dsUnpack = sc.dsUnpack[lowIdx * sc.compImages.size() + compIdx];

    if (!sd.fullEyeMode) {
        int32_t roiLowW = std::min<int32_t>(sd.foveatedRoiLowPx, static_cast<int32_t>(sc.lowW));
        int32_t roiLowH = std::min<int32_t>(sd.foveatedRoiLowPx, static_cast<int32_t>(sc.lowH));
        roiLowW = (roiLowW / 4) * 4;
        roiLowH = (roiLowH / 4) * 4;
        int32_t roiLowX = ((static_cast<int32_t>(sc.lowW) - roiLowW) / 8) * 4;
        int32_t roiLowY = ((static_cast<int32_t>(sc.lowH) - roiLowH) / 8) * 4;
        int32_t mw = roiLowW / 4;
        int32_t mh = roiLowH / 4;
        int32_t bpr = (mw + 31) / 32;

        bool okNpu = false;
        if (sd.npuReady) {
            double t0 = nowMs();
            PushPack pPack = {roiLowX, roiLowY, mw, mh, bpr, static_cast<int32_t>(sc.lowW), static_cast<int32_t>(sc.lowH)};
            recordAndSubmitPack(sd, lowImg, dsPack, pPack);
            double t1 = nowMs();
            packMsAcc += (t1 - t0);

            okNpu = runDaemonStrip(sd, static_cast<uint32_t>(mw), static_cast<uint32_t>(mh), 0, static_cast<uint32_t>(mh));
            cdspMsAcc += (nowMs() - t1);
        }

        double t2 = nowMs();
        int32_t feather = (roiLowW * 2 < static_cast<int32_t>(sc.outW)) ? 32 : 0;
        PushUnpack pUnpack = {
            static_cast<int32_t>(sc.lowW), static_cast<int32_t>(sc.lowH),
            static_cast<int32_t>(sc.outW), static_cast<int32_t>(sc.outH),
            roiLowX * 2, roiLowY * 2, roiLowW * 2, roiLowH * 2,
            bpr, okNpu ? 1 : 0, feather, 0
        };
        recordAndSubmitUnpack(sd, lowImg, compImg, dsUnpack, pUnpack, true, true);
        unpackMsAcc += (nowMs() - t2);
        usedNpu = okNpu;
    } else {
        // Full-eye 2-strip mode with 4-macro-row (16 low-res px) halo overlap across horizontal seam
        int32_t mw = static_cast<int32_t>(sc.lowW) / 4;
        int32_t mhTotal = static_cast<int32_t>(sc.lowH) / 4;
        int32_t mhTop = mhTotal / 2;
        int32_t mhBot = mhTotal - mhTop;
        int32_t bpr = (mw + 31) / 32;

        struct StripSpec { int32_t roiY; int32_t mhIn; int32_t yKeep0; int32_t mhOut; int32_t outY; };
        int32_t halo = std::min<int32_t>(4, mhBot);
        StripSpec strips[2] = {
            {0,                       mhTop + halo, 0,    mhTop, 0},
            {(mhTop - halo) * 4,      mhBot + halo, halo, mhBot, mhTop * 8},
        };

        bool allOk = sd.npuReady;
        for (int s = 0; s < 2 && allOk; s++) {
            double t0 = nowMs();
            PushPack pPack = {0, strips[s].roiY, mw, strips[s].mhIn, bpr,
                              static_cast<int32_t>(sc.lowW), static_cast<int32_t>(sc.lowH)};
            recordAndSubmitPack(sd, lowImg, dsPack, pPack);
            double t1 = nowMs();
            packMsAcc += (t1 - t0);

            allOk = runDaemonStrip(sd, static_cast<uint32_t>(mw), static_cast<uint32_t>(strips[s].mhIn),
                                   static_cast<uint32_t>(strips[s].yKeep0), static_cast<uint32_t>(strips[s].mhOut));
            cdspMsAcc += (nowMs() - t1);
            if (!allOk) break;

            double t2 = nowMs();
            PushUnpack pUnpack = {
                static_cast<int32_t>(sc.lowW), static_cast<int32_t>(sc.lowH),
                static_cast<int32_t>(sc.outW), static_cast<int32_t>(sc.outH),
                0, strips[s].outY, static_cast<int32_t>(sc.outW), strips[s].mhOut * 8,
                bpr, 1, 0, 1
            };
            recordAndSubmitUnpack(sd, lowImg, compImg, dsUnpack, pUnpack, s == 0, s == 1);
            unpackMsAcc += (nowMs() - t2);
        }

        if (!allOk) {
            double t2 = nowMs();
            PushUnpack fb = {
                static_cast<int32_t>(sc.lowW), static_cast<int32_t>(sc.lowH),
                static_cast<int32_t>(sc.outW), static_cast<int32_t>(sc.outH),
                0, 0, static_cast<int32_t>(sc.outW), static_cast<int32_t>(sc.outH),
                bpr, 0, 0, 0
            };
            recordAndSubmitUnpack(sd, lowImg, compImg, dsUnpack, fb, true, true);
            unpackMsAcc += (nowMs() - t2);
        }
        usedNpu = allOk;
    }

    id.nextReleaseSwapchainImage(sc.compSwapchain, &relInfo);
}

// --- Intercepted OpenXR Entry Points ---

static XrResult XRAPI_CALL layer_xrEnumerateViewConfigurationViews(
    XrInstance instance, XrSystemId systemId, XrViewConfigurationType viewConfigurationType,
    uint32_t viewCapacityInput, uint32_t* viewCountOutput, XrViewConfigurationView* views
) {
    PFN_xrEnumerateViewConfigurationViews nextFn = nullptr;
    {
        std::lock_guard<std::mutex> lk(gMutex);
        auto it = gInstances.find(hKey(instance));
        if (it == gInstances.end() || !it->second.nextEnumViews) return XR_ERROR_HANDLE_INVALID;
        nextFn = it->second.nextEnumViews;
    }
    XrResult res = nextFn(instance, systemId, viewConfigurationType, viewCapacityInput, viewCountOutput, views);
    if (res == XR_SUCCESS && views != nullptr && viewCapacityInput > 0 &&
        viewConfigurationType == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) {
        uint32_t n = *viewCountOutput;
        for (uint32_t i = 0; i < n; i++) {
            // Advertise 0.5x per-eye render size (aligned to 4 px for s2d4) so the game shades 4x fewer pixels!
            views[i].recommendedImageRectWidth  = ((views[i].recommendedImageRectWidth  / 2) / 4) * 4;
            views[i].recommendedImageRectHeight = ((views[i].recommendedImageRectHeight / 2) / 4) * 4;
        }
    }
    return res;
}

static XrResult XRAPI_CALL layer_xrGetVulkanDeviceExtensionsKHR(
    XrInstance instance, XrSystemId systemId, uint32_t bufferCapacityInput, uint32_t* bufferCountOutput, char* buffer
) {
    PFN_xrGetVulkanDeviceExtensionsKHR nextFn = nullptr;
    {
        std::lock_guard<std::mutex> lk(gMutex);
        auto it = gInstances.find(hKey(instance));
        if (it == gInstances.end() || !it->second.nextGetVkDevExts) return XR_ERROR_FUNCTION_UNSUPPORTED;
        nextFn = it->second.nextGetVkDevExts;
    }
    uint32_t baseLen = 0;
    XrResult r = nextFn(instance, systemId, 0, &baseLen, nullptr);
    if (r != XR_SUCCESS) return r;

    std::string exts(baseLen ? baseLen - 1 : 0, '\0');
    if (baseLen > 0) {
        r = nextFn(instance, systemId, baseLen, &baseLen, exts.data());
        if (r != XR_SUCCESS) return r;
        if (!exts.empty() && exts.back() == '\0') exts.pop_back();
    }
    const char* needed[] = {
        "VK_KHR_external_memory",
        "VK_KHR_external_memory_fd",
        "VK_EXT_external_memory_dma_buf",
    };
    for (const char* ext : needed) {
        if (exts.find(ext) == std::string::npos) {
            if (!exts.empty()) exts += ' ';
            exts += ext;
        }
    }
    uint32_t total = static_cast<uint32_t>(exts.size() + 1);
    *bufferCountOutput = total;
    if (bufferCapacityInput == 0) return XR_SUCCESS;
    if (bufferCapacityInput < total) return XR_ERROR_SIZE_INSUFFICIENT;
    std::memcpy(buffer, exts.c_str(), total);
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL layer_xrCreateVulkanDeviceKHR(
    XrInstance instance, const XrVulkanDeviceCreateInfoKHR* createInfo, VkDevice* vulkanDevice, VkResult* vulkanResult
) {
    PFN_xrCreateVulkanDeviceKHR nextFn = nullptr;
    {
        std::lock_guard<std::mutex> lk(gMutex);
        auto it = gInstances.find(hKey(instance));
        if (it == gInstances.end() || !it->second.nextCreateVkDev) return XR_ERROR_FUNCTION_UNSUPPORTED;
        nextFn = it->second.nextCreateVkDev;
    }
    std::vector<const char*> exts;
    if (createInfo->vulkanCreateInfo) {
        for (uint32_t i = 0; i < createInfo->vulkanCreateInfo->enabledExtensionCount; i++) {
            exts.push_back(createInfo->vulkanCreateInfo->ppEnabledExtensionNames[i]);
        }
    }
    const char* needed[] = {
        "VK_KHR_external_memory",
        "VK_KHR_external_memory_fd",
        "VK_EXT_external_memory_dma_buf",
    };
    for (const char* req : needed) {
        bool found = false;
        for (const char* cur : exts) {
            if (std::strcmp(cur, req) == 0) { found = true; break; }
        }
        if (!found) exts.push_back(req);
    }
    VkDeviceCreateInfo modVk = *createInfo->vulkanCreateInfo;
    modVk.enabledExtensionCount = static_cast<uint32_t>(exts.size());
    modVk.ppEnabledExtensionNames = exts.data();

    XrVulkanDeviceCreateInfoKHR modXr = *createInfo;
    modXr.vulkanCreateInfo = &modVk;
    return nextFn(instance, &modXr, vulkanDevice, vulkanResult);
}

static XrResult XRAPI_CALL layer_xrCreateSession(
    XrInstance instance, const XrSessionCreateInfo* createInfo, XrSession* session
) {
    InstanceData id;
    {
        std::lock_guard<std::mutex> lk(gMutex);
        auto it = gInstances.find(hKey(instance));
        if (it == gInstances.end()) return XR_ERROR_HANDLE_INVALID;
        id = it->second;
    }
    XrResult res = id.nextCreateSession(instance, createInfo, session);
    if (res != XR_SUCCESS) return res;

    const XrGraphicsBindingVulkanKHR* vkBind = nullptr;
    for (const auto* p = reinterpret_cast<const XrBaseInStructure*>(createInfo->next); p != nullptr; p = p->next) {
        if (p->type == XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR) {
            vkBind = reinterpret_cast<const XrGraphicsBindingVulkanKHR*>(p);
            break;
        }
    }

    SessionData sd;
    sd.session = *session;
    sd.instance = instance;
    if (vkBind && vkBind->device != VK_NULL_HANDLE) {
        sd.vkInstance = vkBind->instance;
        sd.vkPhys = vkBind->physicalDevice;
        sd.vkDevice = vkBind->device;
        sd.queueFamily = vkBind->queueFamilyIndex;
        vkGetDeviceQueue(sd.vkDevice, vkBind->queueFamilyIndex, vkBind->queueIndex, &sd.vkQueue);
        initVulkanPipelines(sd);
    }

    std::lock_guard<std::mutex> lk(gMutex);
    gSessions[hKey(*session)] = sd;
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL layer_xrDestroySession(XrSession session) {
    SessionData sd;
    InstanceData id;
    {
        std::lock_guard<std::mutex> lk(gMutex);
        auto it = gSessions.find(hKey(session));
        if (it == gSessions.end()) return XR_ERROR_HANDLE_INVALID;
        sd = it->second;
        gSessions.erase(it);
        id = gInstances[hKey(sd.instance)];
    }
    if (sd.vkDevice != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(sd.vkDevice);
        if (sd.cmdPool)       vkDestroyCommandPool(sd.vkDevice, sd.cmdPool, nullptr);
        if (sd.descPool)      vkDestroyDescriptorPool(sd.vkDevice, sd.descPool, nullptr);
        if (sd.pipePack)      vkDestroyPipeline(sd.vkDevice, sd.pipePack, nullptr);
        if (sd.pipeUnpack)    vkDestroyPipeline(sd.vkDevice, sd.pipeUnpack, nullptr);
        if (sd.plPack)        vkDestroyPipelineLayout(sd.vkDevice, sd.plPack, nullptr);
        if (sd.plUnpack)      vkDestroyPipelineLayout(sd.vkDevice, sd.plUnpack, nullptr);
        if (sd.dslPack)       vkDestroyDescriptorSetLayout(sd.vkDevice, sd.dslPack, nullptr);
        if (sd.dslUnpack)     vkDestroyDescriptorSetLayout(sd.vkDevice, sd.dslUnpack, nullptr);
        if (sd.modPack)       vkDestroyShaderModule(sd.vkDevice, sd.modPack, nullptr);
        if (sd.modUnpack)     vkDestroyShaderModule(sd.vkDevice, sd.modUnpack, nullptr);
        if (sd.linearSampler) vkDestroySampler(sd.vkDevice, sd.linearSampler, nullptr);
        if (sd.bufIn)         vkDestroyBuffer(sd.vkDevice, sd.bufIn, nullptr);
        if (sd.bufOut)        vkDestroyBuffer(sd.vkDevice, sd.bufOut, nullptr);
        if (sd.importedMem)   vkFreeMemory(sd.vkDevice, sd.importedMem, nullptr);
    }
    if (sd.daemonSock >= 0) {
        SfVrReq idleReq = {SF_VR_PROTO_MAGIC, SF_VR_OP_IDLE, 0, 0, 0, 0, 0, 0};
        SfVrResp idleResp = {};
        sendExact(sd.daemonSock, &idleReq, sizeof(idleReq));
        recvExact(sd.daemonSock, &idleResp, sizeof(idleResp));
        close(sd.daemonSock);
    }
    if (sd.dmabufFd >= 0) close(sd.dmabufFd);
    return id.nextDestroySession(session);
}

static XrResult XRAPI_CALL layer_xrCreateSwapchain(
    XrSession session, const XrSwapchainCreateInfo* createInfo, XrSwapchain* swapchain
) {
    SessionData sd;
    InstanceData id;
    {
        std::lock_guard<std::mutex> lk(gMutex);
        auto it = gSessions.find(hKey(session));
        if (it == gSessions.end()) return XR_ERROR_HANDLE_INVALID;
        sd = it->second;
        id = gInstances[hKey(sd.instance)];
    }

    bool eligible = (sd.vkDevice != VK_NULL_HANDLE) &&
                    (createInfo->usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) &&
                    createInfo->arraySize == 1 && createInfo->sampleCount == 1 &&
                    (createInfo->width % 4 == 0) && (createInfo->height % 4 == 0);

    if (!eligible) {
        XrResult r = id.nextCreateSwapchain(session, createInfo, swapchain);
        if (r == XR_SUCCESS) {
            SwapchainData passthru;
            passthru.appHandle = *swapchain;
            passthru.compSwapchain = *swapchain;
            passthru.session = session;
            passthru.upscaled = false;
            std::lock_guard<std::mutex> lk(gMutex);
            gSwapchains[hKey(*swapchain)] = passthru;
        }
        return r;
    }

    XrSwapchainCreateInfo compCi = *createInfo;
    compCi.width = createInfo->width * 2;
    compCi.height = createInfo->height * 2;
    compCi.usageFlags |= XR_SWAPCHAIN_USAGE_UNORDERED_ACCESS_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    // Storage image requires UNORM view compatibility:
    if (compCi.format == VK_FORMAT_R8G8B8A8_SRGB) compCi.format = VK_FORMAT_R8G8B8A8_UNORM;

    XrSwapchain compSc = nullptr;
    XrResult r = id.nextCreateSwapchain(session, &compCi, &compSc);
    if (r != XR_SUCCESS) return r;

    uint32_t imgCount = 0;
    id.nextEnumSwapchainImages(compSc, 0, &imgCount, nullptr);
    std::vector<XrSwapchainImageVulkanKHR> compVkImgs(imgCount);
    for (uint32_t i = 0; i < imgCount; i++) {
        compVkImgs[i] = {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR, nullptr, VK_NULL_HANDLE};
    }
    id.nextEnumSwapchainImages(compSc, imgCount, &imgCount, reinterpret_cast<XrSwapchainImageBaseHeader*>(compVkImgs.data()));

    SwapchainData sc;
    sc.session = session;
    sc.compSwapchain = compSc;
    sc.upscaled = true;
    sc.lowW = createInfo->width;
    sc.lowH = createInfo->height;
    sc.outW = compCi.width;
    sc.outH = compCi.height;
    sc.vkFormat = static_cast<VkFormat>(compCi.format);

    for (uint32_t i = 0; i < imgCount; i++) {
        sc.compImages.push_back(compVkImgs[i].image);

        VkImageViewCreateInfo cvCi = {};
        cvCi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        cvCi.image = compVkImgs[i].image;
        cvCi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        cvCi.format = sc.vkFormat;
        cvCi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView cView = VK_NULL_HANDLE;
        vkCreateImageView(sd.vkDevice, &cvCi, nullptr, &cView);
        sc.compViews.push_back(cView);

        VkImageCreateInfo liCi = {};
        liCi.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        liCi.imageType = VK_IMAGE_TYPE_2D;
        liCi.format = sc.vkFormat;
        liCi.extent = {sc.lowW, sc.lowH, 1};
        liCi.mipLevels = 1;
        liCi.arrayLayers = 1;
        liCi.samples = VK_SAMPLE_COUNT_1_BIT;
        liCi.tiling = VK_IMAGE_TILING_OPTIMAL;
        liCi.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                     VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        liCi.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImage lImg = VK_NULL_HANDLE;
        vkCreateImage(sd.vkDevice, &liCi, nullptr, &lImg);

        VkMemoryRequirements mreq = {};
        vkGetImageMemoryRequirements(sd.vkDevice, lImg, &mreq);
        uint32_t mt = findMemoryType(sd.vkPhys, mreq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, mreq.size, mt};
        VkDeviceMemory lMem = VK_NULL_HANDLE;
        vkAllocateMemory(sd.vkDevice, &mai, nullptr, &lMem);
        vkBindImageMemory(sd.vkDevice, lImg, lMem, 0);

        VkImageView lView = VK_NULL_HANDLE;
        cvCi.image = lImg;
        vkCreateImageView(sd.vkDevice, &cvCi, nullptr, &lView);

        sc.lowImages.push_back(lImg);
        sc.lowMems.push_back(lMem);
        sc.lowViews.push_back(lView);

        // Allocate & write pack descriptor set for lowImages[i]
        VkDescriptorSet dsP = VK_NULL_HANDLE;
        VkDescriptorSetAllocateInfo dsAi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, sd.descPool, 1, &sd.dslPack};
        vkAllocateDescriptorSets(sd.vkDevice, &dsAi, &dsP);

        VkDescriptorImageInfo diLow = {sd.linearSampler, lView, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorBufferInfo dbIn = {sd.bufIn, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet wP[2] = {};
        wP[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dsP, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diLow, nullptr, nullptr};
        wP[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dsP, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dbIn, nullptr};
        vkUpdateDescriptorSets(sd.vkDevice, 2, wP, 0, nullptr);
        sc.dsPack.push_back(dsP);
    }

    // Allocate & write unpack descriptor sets for every (lowIdx, compIdx) pair
    for (uint32_t li = 0; li < imgCount; li++) {
        for (uint32_t ci = 0; ci < imgCount; ci++) {
            VkDescriptorSet dsU = VK_NULL_HANDLE;
            VkDescriptorSetAllocateInfo dsAi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, sd.descPool, 1, &sd.dslUnpack};
            vkAllocateDescriptorSets(sd.vkDevice, &dsAi, &dsU);

            VkDescriptorImageInfo diLow = {sd.linearSampler, sc.lowViews[li], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkDescriptorBufferInfo dbOut = {sd.bufOut, 0, VK_WHOLE_SIZE};
            VkDescriptorImageInfo diComp = {VK_NULL_HANDLE, sc.compViews[ci], VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet wU[3] = {};
            wU[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dsU, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diLow, nullptr, nullptr};
            wU[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dsU, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dbOut, nullptr};
            wU[2] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, dsU, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &diComp, nullptr, nullptr};
            vkUpdateDescriptorSets(sd.vkDevice, 3, wU, 0, nullptr);
            sc.dsUnpack.push_back(dsU);
        }
    }

    // Transition lowImages to GENERAL initially
    vkResetCommandBuffer(sd.cmdBuf, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    vkBeginCommandBuffer(sd.cmdBuf, &bi);
    for (VkImage img : sc.lowImages) {
        VkImageMemoryBarrier b = {};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(sd.cmdBuf, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &b);
    }
    vkEndCommandBuffer(sd.cmdBuf);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &sd.cmdBuf, 0, nullptr};
    vkQueueSubmit(sd.vkQueue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(sd.vkQueue);

    std::lock_guard<std::mutex> lk(gMutex);
    XrSwapchain synth = reinterpret_cast<XrSwapchain>(gNextSwapchainId++);
    sc.appHandle = synth;
    *swapchain = synth;
    gSwapchains[hKey(synth)] = std::move(sc);
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL layer_xrDestroySwapchain(XrSwapchain swapchain) {
    SwapchainData sc;
    SessionData sd;
    InstanceData id;
    {
        std::lock_guard<std::mutex> lk(gMutex);
        auto it = gSwapchains.find(hKey(swapchain));
        if (it == gSwapchains.end()) return XR_ERROR_HANDLE_INVALID;
        sc = std::move(it->second);
        gSwapchains.erase(it);
        sd = gSessions[hKey(sc.session)];
        id = gInstances[hKey(sd.instance)];
    }
    if (sc.upscaled && sd.vkDevice != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(sd.vkDevice);
        for (VkImageView v : sc.compViews) vkDestroyImageView(sd.vkDevice, v, nullptr);
        for (VkImageView v : sc.lowViews)  vkDestroyImageView(sd.vkDevice, v, nullptr);
        for (VkImage img : sc.lowImages)   vkDestroyImage(sd.vkDevice, img, nullptr);
        for (VkDeviceMemory m : sc.lowMems) vkFreeMemory(sd.vkDevice, m, nullptr);
    }
    return id.nextDestroySwapchain(sc.compSwapchain);
}

static XrResult XRAPI_CALL layer_xrEnumerateSwapchainImages(
    XrSwapchain swapchain, uint32_t imageCapacityInput, uint32_t* imageCountOutput, XrSwapchainImageBaseHeader* images
) {
    SwapchainData sc;
    InstanceData id;
    {
        std::lock_guard<std::mutex> lk(gMutex);
        auto it = gSwapchains.find(hKey(swapchain));
        if (it == gSwapchains.end()) return XR_ERROR_HANDLE_INVALID;
        sc = it->second;
        id = gInstances[hKey(gSessions[hKey(sc.session)].instance)];
    }
    if (!sc.upscaled) {
        return id.nextEnumSwapchainImages(sc.compSwapchain, imageCapacityInput, imageCountOutput, images);
    }
    uint32_t count = static_cast<uint32_t>(sc.lowImages.size());
    *imageCountOutput = count;
    if (imageCapacityInput == 0) return XR_SUCCESS;
    if (imageCapacityInput < count) return XR_ERROR_SIZE_INSUFFICIENT;
    auto* vkImgs = reinterpret_cast<XrSwapchainImageVulkanKHR*>(images);
    for (uint32_t i = 0; i < count; i++) {
        vkImgs[i].image = sc.lowImages[i];
    }
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL layer_xrAcquireSwapchainImage(
    XrSwapchain swapchain, const XrSwapchainImageAcquireInfo* acquireInfo, uint32_t* index
) {
    std::lock_guard<std::mutex> lk(gMutex);
    auto it = gSwapchains.find(hKey(swapchain));
    if (it == gSwapchains.end()) return XR_ERROR_HANDLE_INVALID;
    if (!it->second.upscaled) {
        auto& id = gInstances[hKey(gSessions[hKey(it->second.session)].instance)];
        return id.nextAcquireSwapchainImage(it->second.compSwapchain, acquireInfo, index);
    }
    *index = (it->second.lastReleasedIdx + 1) % static_cast<uint32_t>(it->second.lowImages.size());
    it->second.lastReleasedIdx = *index;
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL layer_xrWaitSwapchainImage(
    XrSwapchain swapchain, const XrSwapchainImageWaitInfo* waitInfo
) {
    std::lock_guard<std::mutex> lk(gMutex);
    auto it = gSwapchains.find(hKey(swapchain));
    if (it == gSwapchains.end()) return XR_ERROR_HANDLE_INVALID;
    if (!it->second.upscaled) {
        auto& id = gInstances[hKey(gSessions[hKey(it->second.session)].instance)];
        return id.nextWaitSwapchainImage(it->second.compSwapchain, waitInfo);
    }
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL layer_xrReleaseSwapchainImage(
    XrSwapchain swapchain, const XrSwapchainImageReleaseInfo* releaseInfo
) {
    std::lock_guard<std::mutex> lk(gMutex);
    auto it = gSwapchains.find(hKey(swapchain));
    if (it == gSwapchains.end()) return XR_ERROR_HANDLE_INVALID;
    if (!it->second.upscaled) {
        auto& id = gInstances[hKey(gSessions[hKey(it->second.session)].instance)];
        return id.nextReleaseSwapchainImage(it->second.compSwapchain, releaseInfo);
    }
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL layer_xrEndFrame(XrSession session, const XrFrameEndInfo* frameEndInfo) {
    double tFrame0 = nowMs();
    InstanceData id;
    SessionData* sdPtr = nullptr;
    {
        std::lock_guard<std::mutex> lk(gMutex);
        auto it = gSessions.find(hKey(session));
        if (it == gSessions.end()) return XR_ERROR_HANDLE_INVALID;
        sdPtr = &it->second;
        id = gInstances[hKey(sdPtr->instance)];
    }

    std::vector<const XrCompositionLayerBaseHeader*> modLayers;
    std::vector<XrCompositionLayerProjection> modProjections;
    std::vector<std::vector<XrCompositionLayerProjectionView>> modViewsStorage;

    double packMs = 0.0, cdspMs = 0.0, unpackMs = 0.0;
    uint64_t npuEyes = 0, fbEyes = 0;

    if (frameEndInfo && frameEndInfo->layerCount > 0 && frameEndInfo->layers) {
        modLayers.reserve(frameEndInfo->layerCount);
        modProjections.reserve(frameEndInfo->layerCount);
        modViewsStorage.reserve(frameEndInfo->layerCount);

        for (uint32_t li = 0; li < frameEndInfo->layerCount; li++) {
            const XrCompositionLayerBaseHeader* hdr = frameEndInfo->layers[li];
            if (!hdr || hdr->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                modLayers.push_back(hdr);
                continue;
            }
            const auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(hdr);
            std::vector<XrCompositionLayerProjectionView> viewsCopy(proj->views, proj->views + proj->viewCount);
            bool anyUpscaled = false;

            for (uint32_t vi = 0; vi < proj->viewCount; vi++) {
                SwapchainData* scPtr = nullptr;
                {
                    std::lock_guard<std::mutex> lk(gMutex);
                    auto sit = gSwapchains.find(hKey(viewsCopy[vi].subImage.swapchain));
                    if (sit != gSwapchains.end() && sit->second.upscaled) {
                        scPtr = &sit->second;
                    }
                }
                if (!scPtr) continue;
                anyUpscaled = true;
                bool usedNpu = false;
                upscaleOneEye(id, *sdPtr, *scPtr, packMs, cdspMs, unpackMs, usedNpu);
                if (usedNpu) npuEyes++; else fbEyes++;

                viewsCopy[vi].subImage.swapchain = scPtr->compSwapchain;
                viewsCopy[vi].subImage.imageRect.offset = {0, 0};
                viewsCopy[vi].subImage.imageRect.extent = {
                    static_cast<int32_t>(scPtr->outW),
                    static_cast<int32_t>(scPtr->outH),
                };
            }

            if (anyUpscaled) {
                modViewsStorage.push_back(std::move(viewsCopy));
                XrCompositionLayerProjection newProj = *proj;
                newProj.views = modViewsStorage.back().data();
                modProjections.push_back(newProj);
                modLayers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&modProjections.back()));
            } else {
                modLayers.push_back(hdr);
            }
        }
    }

    XrFrameEndInfo modEnd = *frameEndInfo;
    if (!modLayers.empty()) {
        modEnd.layers = modLayers.data();
    }
    XrResult res = id.nextEndFrame(session, &modEnd);
    double totalMs = nowMs() - tFrame0;

    {
        std::lock_guard<std::mutex> lk(gMutex);
        gStats.frames++;
        gStats.npu_eyes += npuEyes;
        gStats.fallback_eyes += fbEyes;
        gStats.last_pack_ms = packMs;
        gStats.last_cdsp_ms = cdspMs;
        gStats.last_unpack_ms = unpackMs;
        gStats.last_endframe_ms = totalMs;
    }
    return res;
}

static XrResult XRAPI_CALL layer_xrDestroyInstance(XrInstance instance) {
    PFN_xrDestroyInstance nextFn = nullptr;
    {
        std::lock_guard<std::mutex> lk(gMutex);
        auto it = gInstances.find(hKey(instance));
        if (it == gInstances.end()) return XR_ERROR_HANDLE_INVALID;
        nextFn = it->second.nextDestroyInstance;
        gInstances.erase(it);
    }
    return nextFn ? nextFn(instance) : XR_SUCCESS;
}

static XrResult XRAPI_CALL layer_xrGetInstanceProcAddr(
    XrInstance instance, const char* name, PFN_xrVoidFunction* function
) {
    if (!name || !function) return XR_ERROR_VALIDATION_FAILURE;
    if (std::strcmp(name, "xrGetInstanceProcAddr") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(layer_xrGetInstanceProcAddr);
        return XR_SUCCESS;
    }
    if (std::strcmp(name, "xrDestroyInstance") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(layer_xrDestroyInstance);
        return XR_SUCCESS;
    }
    if (std::strcmp(name, "xrEnumerateViewConfigurationViews") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(layer_xrEnumerateViewConfigurationViews);
        return XR_SUCCESS;
    }
    if (std::strcmp(name, "xrGetVulkanDeviceExtensionsKHR") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(layer_xrGetVulkanDeviceExtensionsKHR);
        return XR_SUCCESS;
    }
    if (std::strcmp(name, "xrCreateVulkanDeviceKHR") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(layer_xrCreateVulkanDeviceKHR);
        return XR_SUCCESS;
    }
    if (std::strcmp(name, "xrCreateSession") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(layer_xrCreateSession);
        return XR_SUCCESS;
    }
    if (std::strcmp(name, "xrDestroySession") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(layer_xrDestroySession);
        return XR_SUCCESS;
    }
    if (std::strcmp(name, "xrCreateSwapchain") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(layer_xrCreateSwapchain);
        return XR_SUCCESS;
    }
    if (std::strcmp(name, "xrDestroySwapchain") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(layer_xrDestroySwapchain);
        return XR_SUCCESS;
    }
    if (std::strcmp(name, "xrEnumerateSwapchainImages") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(layer_xrEnumerateSwapchainImages);
        return XR_SUCCESS;
    }
    if (std::strcmp(name, "xrAcquireSwapchainImage") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(layer_xrAcquireSwapchainImage);
        return XR_SUCCESS;
    }
    if (std::strcmp(name, "xrWaitSwapchainImage") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(layer_xrWaitSwapchainImage);
        return XR_SUCCESS;
    }
    if (std::strcmp(name, "xrReleaseSwapchainImage") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(layer_xrReleaseSwapchainImage);
        return XR_SUCCESS;
    }
    if (std::strcmp(name, "xrEndFrame") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(layer_xrEndFrame);
        return XR_SUCCESS;
    }

    PFN_xrGetInstanceProcAddr nextGipa = nullptr;
    {
        std::lock_guard<std::mutex> lk(gMutex);
        auto it = gInstances.find(hKey(instance));
        if (it != gInstances.end()) nextGipa = it->second.nextGetProcAddr;
    }
    return nextGipa ? nextGipa(instance, name, function) : XR_ERROR_FUNCTION_UNSUPPORTED;
}

static XrResult XRAPI_CALL layer_xrCreateApiLayerInstance(
    const XrInstanceCreateInfo* info, const XrApiLayerCreateInfo* apiLayerInfo, XrInstance* instance
) {
    if (!info || !apiLayerInfo || !apiLayerInfo->nextInfo ||
        apiLayerInfo->nextInfo->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO) {
        return XR_ERROR_VALIDATION_FAILURE;
    }
    XrApiLayerCreateInfo nextLayerInfo = *apiLayerInfo;
    nextLayerInfo.nextInfo = apiLayerInfo->nextInfo->next;

    PFN_xrGetInstanceProcAddr nextGipa = apiLayerInfo->nextInfo->nextGetInstanceProcAddr;
    PFN_xrCreateApiLayerInstance nextCreate = apiLayerInfo->nextInfo->nextCreateApiLayerInstance;

    XrResult res = nextCreate(info, &nextLayerInfo, instance);
    if (res != XR_SUCCESS) return res;

    InstanceData id;
    id.instance = *instance;
    id.nextGetProcAddr = nextGipa;
    nextGipa(*instance, "xrDestroyInstance", reinterpret_cast<PFN_xrVoidFunction*>(&id.nextDestroyInstance));
    nextGipa(*instance, "xrEnumerateViewConfigurationViews", reinterpret_cast<PFN_xrVoidFunction*>(&id.nextEnumViews));
    nextGipa(*instance, "xrGetVulkanDeviceExtensionsKHR", reinterpret_cast<PFN_xrVoidFunction*>(&id.nextGetVkDevExts));
    nextGipa(*instance, "xrCreateVulkanDeviceKHR", reinterpret_cast<PFN_xrVoidFunction*>(&id.nextCreateVkDev));
    nextGipa(*instance, "xrCreateSession", reinterpret_cast<PFN_xrVoidFunction*>(&id.nextCreateSession));
    nextGipa(*instance, "xrDestroySession", reinterpret_cast<PFN_xrVoidFunction*>(&id.nextDestroySession));
    nextGipa(*instance, "xrCreateSwapchain", reinterpret_cast<PFN_xrVoidFunction*>(&id.nextCreateSwapchain));
    nextGipa(*instance, "xrDestroySwapchain", reinterpret_cast<PFN_xrVoidFunction*>(&id.nextDestroySwapchain));
    nextGipa(*instance, "xrEnumerateSwapchainImages", reinterpret_cast<PFN_xrVoidFunction*>(&id.nextEnumSwapchainImages));
    nextGipa(*instance, "xrAcquireSwapchainImage", reinterpret_cast<PFN_xrVoidFunction*>(&id.nextAcquireSwapchainImage));
    nextGipa(*instance, "xrWaitSwapchainImage", reinterpret_cast<PFN_xrVoidFunction*>(&id.nextWaitSwapchainImage));
    nextGipa(*instance, "xrReleaseSwapchainImage", reinterpret_cast<PFN_xrVoidFunction*>(&id.nextReleaseSwapchainImage));
    nextGipa(*instance, "xrEndFrame", reinterpret_cast<PFN_xrVoidFunction*>(&id.nextEndFrame));

    std::lock_guard<std::mutex> lk(gMutex);
    gInstances[hKey(*instance)] = id;
    return XR_SUCCESS;
}

} // namespace

extern "C" {

__attribute__((visibility("default")))
XrResult XRAPI_CALL xrNegotiateLoaderApiLayerInterface(
    const XrNegotiateLoaderInfo* loaderInfo, const char* /*apiLayerName*/, XrNegotiateApiLayerRequest* apiLayerRequest
) {
    if (!loaderInfo || !apiLayerRequest ||
        loaderInfo->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO ||
        apiLayerRequest->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST) {
        return XR_ERROR_VALIDATION_FAILURE;
    }
    if (loaderInfo->minInterfaceVersion > XR_CURRENT_LOADER_API_LAYER_VERSION ||
        loaderInfo->maxInterfaceVersion < XR_CURRENT_LOADER_API_LAYER_VERSION) {
        return XR_ERROR_API_VERSION_UNSUPPORTED;
    }
    apiLayerRequest->layerInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
    apiLayerRequest->layerApiVersion = XR_CURRENT_API_VERSION;
    apiLayerRequest->getInstanceProcAddr = layer_xrGetInstanceProcAddr;
    apiLayerRequest->createApiLayerInstance = layer_xrCreateApiLayerInstance;
    return XR_SUCCESS;
}

__attribute__((visibility("default")))
void sf_vr_layer_get_stats(SfVrLayerStats* outStats, int reset) {
    std::lock_guard<std::mutex> lk(gMutex);
    if (outStats) *outStats = gStats;
    if (reset) gStats = {};
}

} // extern "C"
