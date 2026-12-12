#include "vk_loader.h"

#include <dlfcn.h>

namespace sfhud {

VkFns vk;

bool vkLoadLibrary(std::string& err) {
    if (vk.vkGetInstanceProcAddr) return true;
    void* lib = nullptr;
    for (const char* name : {"libvulkan.so.1", "libvulkan.so"}) {
        lib = dlopen(name, RTLD_NOW | RTLD_LOCAL);
        if (lib) break;
    }
    if (!lib) {
        err = std::string("cannot dlopen libvulkan.so.1: ") + dlerror();
        return false;
    }
    vk.vkGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
    if (!vk.vkGetInstanceProcAddr) {
        err = "libvulkan has no vkGetInstanceProcAddr";
        return false;
    }
#define SFHUD_LOAD(name)                                                                              \
    vk.name = reinterpret_cast<PFN_##name>(vk.vkGetInstanceProcAddr(VK_NULL_HANDLE, #name));          \
    if (!vk.name) {                                                                                   \
        err = "missing Vulkan global function " #name;                                                \
        return false;                                                                                 \
    }
    SFHUD_VK_GLOBAL_FUNCS(SFHUD_LOAD)
#undef SFHUD_LOAD
    return true;
}

bool vkLoadInstanceFns(VkInstance instance, std::string& err) {
#define SFHUD_LOAD(name)                                                                     \
    vk.name = reinterpret_cast<PFN_##name>(vk.vkGetInstanceProcAddr(instance, #name));       \
    if (!vk.name) {                                                                          \
        err = "missing Vulkan instance function " #name;                                     \
        return false;                                                                        \
    }
    SFHUD_VK_INSTANCE_FUNCS(SFHUD_LOAD)
#undef SFHUD_LOAD
    return true;
}

bool vkLoadDeviceFns(VkDevice device, std::string& err) {
#define SFHUD_LOAD(name)                                                                \
    vk.name = reinterpret_cast<PFN_##name>(vk.vkGetDeviceProcAddr(device, #name));      \
    if (!vk.name) {                                                                     \
        err = "missing Vulkan device function " #name;                                  \
        return false;                                                                   \
    }
    SFHUD_VK_DEVICE_FUNCS(SFHUD_LOAD)
#undef SFHUD_LOAD
    return true;
}

}  // namespace sfhud
