// Vulkan device + instanced SDF UI renderer. Renders the flyout into double-buffered RGBA8 images left in
// VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ready for IVROverlay::SetOverlayTexture(VRVulkanTextureData_t).
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "draw.h"
#include "vk_loader.h"

namespace sfhud {

class FontAtlas;

struct GpuContext {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queueFamily = 0;
    std::string deviceName;

    // choosePhys may return VK_NULL_HANDLE to fall back to the first graphics-capable device.
    bool create(const std::vector<std::string>& instanceExts,
                const std::function<VkPhysicalDevice(VkInstance)>& choosePhys,
                const std::function<std::vector<std::string>(VkPhysicalDevice)>& deviceExts, std::string& err);
    void destroy();
};

class UiRenderer {
public:
    bool init(GpuContext& gpu, uint32_t width, uint32_t height, const FontAtlas& font, std::string& err);
    void destroy();
    // Renders into the next image of the swap pair and waits for completion (sub-millisecond on Adreno).
    bool render(const DrawList& dl, Color clear, std::string& err);
    bool readback(std::vector<uint8_t>& rgba, std::string& err);

    VkImage currentImage() const { return targets_[current_].image; }
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    VkFormat format() const { return VK_FORMAT_R8G8B8A8_UNORM; }
    uint64_t framesRendered() const { return frames_; }

private:
    struct Target {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkFramebuffer framebuffer = VK_NULL_HANDLE;
    };
    struct Buffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        void* mapped = nullptr;
        VkDeviceSize size = 0;
    };
    bool createBuffer(VkDeviceSize size, VkBufferUsageFlags usage, Buffer& out, std::string& err);
    void destroyBuffer(Buffer& b);
    bool allocImageMemory(VkImage image, VkMemoryPropertyFlags props, VkDeviceMemory& mem, std::string& err);
    int memoryType(uint32_t bits, VkMemoryPropertyFlags props) const;
    bool uploadFont(const FontAtlas& font, std::string& err);
    bool uploadFontPixels(const FontAtlas& font, bool initialUndefined, std::string& err);
    bool createPipeline(std::string& err);
    bool submitAndWait(std::string& err);

    GpuContext* gpu_ = nullptr;
    const FontAtlas* font_ = nullptr;
    uint32_t fontW_ = 0, fontH_ = 0;
    uint64_t uploadedFontRev_ = 0;
    uint32_t width_ = 0, height_ = 0;
    Target targets_[2];
    int current_ = 0;
    VkRenderPass renderPass_ = VK_NULL_HANDLE;
    VkImage fontImage_ = VK_NULL_HANDLE;
    VkDeviceMemory fontMemory_ = VK_NULL_HANDLE;
    VkImageView fontView_ = VK_NULL_HANDLE;
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout setLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool descPool_ = VK_NULL_HANDLE;
    VkDescriptorSet descSet_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    VkCommandPool cmdPool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_ = VK_NULL_HANDLE;
    VkFence fence_ = VK_NULL_HANDLE;
    Buffer instances_;
    uint64_t frames_ = 0;
};

bool writePng(const std::string& path, uint32_t width, uint32_t height, const std::vector<uint8_t>& rgba,
              std::string* err = nullptr);
std::string encodePng(uint32_t width, uint32_t height, const std::vector<uint8_t>& rgba);

}  // namespace sfhud
