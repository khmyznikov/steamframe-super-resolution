// dlopen-based Vulkan loader: the HUD binary has no link-time libvulkan dependency, so headless/mock
// builds run anywhere and the device build picks up SteamOS' Turnip ICD via libvulkan.so.1 at runtime.
#pragma once

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <string>

namespace sfhud {

#define SFHUD_VK_GLOBAL_FUNCS(X)          \
    X(vkCreateInstance)                    \
    X(vkEnumerateInstanceExtensionProperties)

#define SFHUD_VK_INSTANCE_FUNCS(X)              \
    X(vkDestroyInstance)                         \
    X(vkEnumeratePhysicalDevices)                \
    X(vkGetPhysicalDeviceProperties)             \
    X(vkGetPhysicalDeviceQueueFamilyProperties)  \
    X(vkGetPhysicalDeviceMemoryProperties)       \
    X(vkGetPhysicalDeviceFormatProperties)       \
    X(vkEnumerateDeviceExtensionProperties)      \
    X(vkCreateDevice)                            \
    X(vkGetDeviceProcAddr)

#define SFHUD_VK_DEVICE_FUNCS(X)       \
    X(vkDestroyDevice)                  \
    X(vkGetDeviceQueue)                 \
    X(vkCreateImage)                    \
    X(vkDestroyImage)                   \
    X(vkGetImageMemoryRequirements)     \
    X(vkAllocateMemory)                 \
    X(vkFreeMemory)                     \
    X(vkBindImageMemory)                \
    X(vkCreateBuffer)                   \
    X(vkDestroyBuffer)                  \
    X(vkGetBufferMemoryRequirements)    \
    X(vkBindBufferMemory)               \
    X(vkMapMemory)                      \
    X(vkUnmapMemory)                    \
    X(vkCreateImageView)                \
    X(vkDestroyImageView)               \
    X(vkCreateSampler)                  \
    X(vkDestroySampler)                 \
    X(vkCreateRenderPass)               \
    X(vkDestroyRenderPass)              \
    X(vkCreateFramebuffer)              \
    X(vkDestroyFramebuffer)             \
    X(vkCreateShaderModule)             \
    X(vkDestroyShaderModule)            \
    X(vkCreatePipelineLayout)           \
    X(vkDestroyPipelineLayout)          \
    X(vkCreateGraphicsPipelines)        \
    X(vkDestroyPipeline)                \
    X(vkCreateDescriptorSetLayout)      \
    X(vkDestroyDescriptorSetLayout)     \
    X(vkCreateDescriptorPool)           \
    X(vkDestroyDescriptorPool)          \
    X(vkAllocateDescriptorSets)         \
    X(vkUpdateDescriptorSets)           \
    X(vkCreateCommandPool)              \
    X(vkDestroyCommandPool)             \
    X(vkAllocateCommandBuffers)         \
    X(vkBeginCommandBuffer)             \
    X(vkEndCommandBuffer)               \
    X(vkResetCommandBuffer)             \
    X(vkCmdBeginRenderPass)             \
    X(vkCmdEndRenderPass)               \
    X(vkCmdBindPipeline)                \
    X(vkCmdBindDescriptorSets)          \
    X(vkCmdBindVertexBuffers)           \
    X(vkCmdPushConstants)               \
    X(vkCmdDraw)                        \
    X(vkCmdSetViewport)                 \
    X(vkCmdSetScissor)                  \
    X(vkCmdPipelineBarrier)             \
    X(vkCmdCopyBufferToImage)           \
    X(vkCmdCopyImageToBuffer)           \
    X(vkQueueSubmit)                    \
    X(vkQueueWaitIdle)                  \
    X(vkDeviceWaitIdle)                 \
    X(vkCreateFence)                    \
    X(vkDestroyFence)                   \
    X(vkWaitForFences)                  \
    X(vkResetFences)

struct VkFns {
    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
#define SFHUD_DECL(name) PFN_##name name = nullptr;
    SFHUD_VK_GLOBAL_FUNCS(SFHUD_DECL)
    SFHUD_VK_INSTANCE_FUNCS(SFHUD_DECL)
    SFHUD_VK_DEVICE_FUNCS(SFHUD_DECL)
#undef SFHUD_DECL
};

extern VkFns vk;

bool vkLoadLibrary(std::string& err);
bool vkLoadInstanceFns(VkInstance instance, std::string& err);
bool vkLoadDeviceFns(VkDevice device, std::string& err);

}  // namespace sfhud
