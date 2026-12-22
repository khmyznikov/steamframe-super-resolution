#ifndef SF_OPENXR_MIN_H
#define SF_OPENXR_MIN_H

/* Minimal ABI-exact Khronos OpenXR 1.0 + XR_KHR_vulkan_enable(2) + Loader Layer v1
 * definitions for 64-bit Linux / Android (aarch64 / x86_64). */

#include <stdint.h>
#include <stddef.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XRAPI_ATTR
#define XRAPI_CALL
#define XRAPI_PTR

typedef uint64_t XrVersion;
typedef uint64_t XrFlags64;
typedef uint64_t XrSystemId;
typedef uint32_t XrBool32;
typedef int64_t  XrTime;
typedef int64_t  XrDuration;
typedef int32_t  XrResult;
typedef int32_t  XrStructureType;
typedef int32_t  XrViewConfigurationType;
typedef int32_t  XrEnvironmentBlendMode;
typedef int32_t  XrEyeVisibility;

typedef struct XrInstance_T*  XrInstance;
typedef struct XrSession_T*   XrSession;
typedef struct XrSpace_T*     XrSpace;
typedef struct XrSwapchain_T* XrSwapchain;

#define XR_TRUE  1u
#define XR_FALSE 0u
#define XR_NO_DURATION 0LL
#define XR_INFINITE_DURATION 0x7fffffffffffffffLL
#define XR_MAX_APPLICATION_NAME_SIZE 128u
#define XR_MAX_ENGINE_NAME_SIZE      128u
#define XR_MAX_API_LAYER_NAME_SIZE   256u
#define XR_API_LAYER_MAX_SETTINGS_PATH_SIZE 512u

#define XR_MAKE_VERSION(major, minor, patch) \
    ((((uint64_t)(major) & 0xffffULL) << 48) | (((uint64_t)(minor) & 0xffffULL) << 32) | ((uint64_t)(patch) & 0xffffffffULL))
#define XR_CURRENT_API_VERSION XR_MAKE_VERSION(1, 0, 34)

/* XrResult codes */
#define XR_SUCCESS                        0
#define XR_ERROR_VALIDATION_FAILURE      -1
#define XR_ERROR_RUNTIME_FAILURE         -2
#define XR_ERROR_OUT_OF_MEMORY           -3
#define XR_ERROR_API_VERSION_UNSUPPORTED -4
#define XR_ERROR_INITIALIZATION_FAILED   -6
#define XR_ERROR_FUNCTION_UNSUPPORTED    -7
#define XR_ERROR_EXTENSION_NOT_PRESENT   -9
#define XR_ERROR_HANDLE_INVALID          -12
#define XR_ERROR_SIZE_INSUFFICIENT       -18

/* XrStructureType codes */
#define XR_TYPE_INSTANCE_CREATE_INFO              3
#define XR_TYPE_VIEW_CONFIGURATION_VIEW           7
#define XR_TYPE_SESSION_CREATE_INFO               8
#define XR_TYPE_SWAPCHAIN_CREATE_INFO             9
#define XR_TYPE_COMPOSITION_LAYER_PROJECTION      35
#define XR_TYPE_COMPOSITION_LAYER_QUAD            36
#define XR_TYPE_FRAME_END_INFO                    44
#define XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW 48
#define XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO      55
#define XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO         56
#define XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO      57
#define XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR       1000025000
#define XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR        1000025001
#define XR_TYPE_VULKAN_INSTANCE_CREATE_INFO_KHR   1000090000
#define XR_TYPE_VULKAN_DEVICE_CREATE_INFO_KHR     1000090001
#define XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR 1000024001
#define XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR          1000024004

/* XR_META_foveation_eye_tracked (natively exported by Steam Frame vrclient.so on Host & Lepton Android) */
#define XR_TYPE_FOVEATION_EYE_TRACKED_PROFILE_CREATE_INFO_META 1000200000
#define XR_TYPE_FOVEATION_EYE_TRACKED_STATE_META               1000200001
#define XR_TYPE_SYSTEM_FOVEATION_EYE_TRACKED_PROPERTIES_META   1000200002
#define XR_FOVEATION_EYE_TRACKED_STATE_VALID_BIT_META          0x00000001ULL

#define XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO 2

/* Swapchain usage flags */
#define XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT 0x00000001ULL
#define XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT 0x00000002ULL
#define XR_SWAPCHAIN_USAGE_UNORDERED_ACCESS_BIT 0x00000004ULL
#define XR_SWAPCHAIN_USAGE_TRANSFER_SRC_BIT     0x00000008ULL
#define XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT     0x00000010ULL
#define XR_SWAPCHAIN_USAGE_SAMPLED_BIT          0x00000020ULL

typedef void (XRAPI_PTR *PFN_xrVoidFunction)(void);

typedef struct XrBaseInStructure {
    XrStructureType type;
    const struct XrBaseInStructure* next;
} XrBaseInStructure;

typedef struct XrBaseOutStructure {
    XrStructureType type;
    struct XrBaseOutStructure* next;
} XrBaseOutStructure;

typedef struct XrApplicationInfo {
    char      applicationName[XR_MAX_APPLICATION_NAME_SIZE];
    uint32_t  applicationVersion;
    char      engineName[XR_MAX_ENGINE_NAME_SIZE];
    uint32_t  engineVersion;
    XrVersion apiVersion;
} XrApplicationInfo;

typedef struct XrInstanceCreateInfo {
    XrStructureType          type;
    const void*              next;
    XrFlags64                createFlags;
    XrApplicationInfo        applicationInfo;
    uint32_t                 enabledApiLayerCount;
    const char* const*       enabledApiLayerNames;
    uint32_t                 enabledExtensionCount;
    const char* const*       enabledExtensionNames;
} XrInstanceCreateInfo;

typedef struct XrViewConfigurationView {
    XrStructureType type;
    void*           next;
    uint32_t        recommendedImageRectWidth;
    uint32_t        maxImageRectWidth;
    uint32_t        recommendedImageRectHeight;
    uint32_t        maxImageRectHeight;
    uint32_t        recommendedSwapchainSampleCount;
    uint32_t        maxSwapchainSampleCount;
} XrViewConfigurationView;

typedef struct XrSessionCreateInfo {
    XrStructureType type;
    const void*     next;
    XrFlags64       createFlags;
    XrSystemId      systemId;
} XrSessionCreateInfo;

typedef struct XrGraphicsBindingVulkanKHR {
    XrStructureType  type;
    const void*      next;
    VkInstance       instance;
    VkPhysicalDevice physicalDevice;
    VkDevice         device;
    uint32_t         queueFamilyIndex;
    uint32_t         queueIndex;
} XrGraphicsBindingVulkanKHR;

typedef struct XrVulkanInstanceCreateInfoKHR {
    XrStructureType              type;
    const void*                  next;
    XrSystemId                   systemId;
    XrFlags64                    createFlags;
    PFN_vkGetInstanceProcAddr    pfnGetInstanceProcAddr;
    const VkInstanceCreateInfo*  vulkanCreateInfo;
    const VkAllocationCallbacks* vulkanAllocator;
} XrVulkanInstanceCreateInfoKHR;

typedef struct XrVulkanDeviceCreateInfoKHR {
    XrStructureType              type;
    const void*                  next;
    XrSystemId                   systemId;
    XrFlags64                    createFlags;
    PFN_vkGetInstanceProcAddr    pfnGetInstanceProcAddr;
    VkPhysicalDevice             vulkanPhysicalDevice;
    const VkDeviceCreateInfo*    vulkanCreateInfo;
    const VkAllocationCallbacks* vulkanAllocator;
} XrVulkanDeviceCreateInfoKHR;

typedef struct XrSwapchainCreateInfo {
    XrStructureType type;
    const void*     next;
    XrFlags64       createFlags;
    XrFlags64       usageFlags;
    int64_t         format;
    uint32_t        sampleCount;
    uint32_t        width;
    uint32_t        height;
    uint32_t        faceCount;
    uint32_t        arraySize;
    uint32_t        mipCount;
} XrSwapchainCreateInfo;

typedef struct XrSwapchainImageBaseHeader {
    XrStructureType type;
    void*           next;
} XrSwapchainImageBaseHeader;

typedef struct XrSwapchainImageVulkanKHR {
    XrStructureType type;
    void*           next;
    VkImage         image;
} XrSwapchainImageVulkanKHR;

typedef struct XrGraphicsBindingOpenGLESAndroidKHR {
    XrStructureType type;
    const void*     next;
    void*           display;
    void*           config;
    void*           context;
} XrGraphicsBindingOpenGLESAndroidKHR;

typedef struct XrSwapchainImageOpenGLESKHR {
    XrStructureType type;
    void*           next;
    uint32_t        image;
} XrSwapchainImageOpenGLESKHR;

typedef struct XrSwapchainImageAcquireInfo {
    XrStructureType type;
    const void*     next;
} XrSwapchainImageAcquireInfo;

typedef struct XrSwapchainImageWaitInfo {
    XrStructureType type;
    const void*     next;
    XrDuration      timeout;
} XrSwapchainImageWaitInfo;

typedef struct XrSwapchainImageReleaseInfo {
    XrStructureType type;
    const void*     next;
} XrSwapchainImageReleaseInfo;

typedef struct XrOffset2Di { int32_t x; int32_t y; } XrOffset2Di;
typedef struct XrExtent2Di { int32_t width; int32_t height; } XrExtent2Di;
typedef struct XrRect2Di   { XrOffset2Di offset; XrExtent2Di extent; } XrRect2Di;
typedef struct XrVector2f  { float x; float y; } XrVector2f;
typedef struct XrExtent2Df { float width; float height; } XrExtent2Df;

typedef struct XrSwapchainSubImage {
    XrSwapchain swapchain;
    XrRect2Di   imageRect;
    uint32_t    imageArrayIndex;
} XrSwapchainSubImage;

typedef struct XrQuaternionf { float x, y, z, w; } XrQuaternionf;
typedef struct XrVector3f    { float x, y, z; } XrVector3f;
typedef struct XrPosef       { XrQuaternionf orientation; XrVector3f position; } XrPosef;
typedef struct XrFovf        { float angleLeft, angleRight, angleUp, angleDown; } XrFovf;

typedef struct XrCompositionLayerBaseHeader {
    XrStructureType type;
    const void*     next;
    XrFlags64       layerFlags;
    XrSpace         space;
} XrCompositionLayerBaseHeader;

typedef struct XrCompositionLayerProjectionView {
    XrStructureType     type;
    const void*         next;
    XrPosef             pose;
    XrFovf              fov;
    XrSwapchainSubImage subImage;
} XrCompositionLayerProjectionView;

typedef struct XrCompositionLayerProjection {
    XrStructureType                         type;
    const void*                             next;
    XrFlags64                               layerFlags;
    XrSpace                                 space;
    uint32_t                                viewCount;
    const XrCompositionLayerProjectionView* views;
} XrCompositionLayerProjection;

typedef struct XrCompositionLayerQuad {
    XrStructureType     type;
    const void*         next;
    XrFlags64           layerFlags;
    XrSpace             space;
    XrEyeVisibility     eyeVisibility;
    XrSwapchainSubImage subImage;
    XrPosef             pose;
    XrExtent2Df         size;
} XrCompositionLayerQuad;

typedef struct XrFoveationEyeTrackedStateMETA {
    XrStructureType type;
    void*           next;
    XrVector2f      foveationCenter[2];
    XrFlags64       flags;
} XrFoveationEyeTrackedStateMETA;

#ifdef __cplusplus
static_assert(sizeof(XrFoveationEyeTrackedStateMETA) == 40, "XrFoveationEyeTrackedStateMETA ABI mismatch");
static_assert(offsetof(XrFoveationEyeTrackedStateMETA, foveationCenter) == 16, "foveationCenter offset mismatch");
static_assert(offsetof(XrFoveationEyeTrackedStateMETA, flags) == 32, "flags offset mismatch");
#endif

typedef struct XrFrameEndInfo {
    XrStructureType                            type;
    const void*                                next;
    XrTime                                     displayTime;
    XrEnvironmentBlendMode                     environmentBlendMode;
    uint32_t                                   layerCount;
    const XrCompositionLayerBaseHeader* const* layers;
} XrFrameEndInfo;

/* Core + Vulkan Extension Function Pointer Typedefs */
typedef XrResult (XRAPI_PTR *PFN_xrGetInstanceProcAddr)(XrInstance instance, const char* name, PFN_xrVoidFunction* function);
typedef XrResult (XRAPI_PTR *PFN_xrDestroyInstance)(XrInstance instance);
typedef XrResult (XRAPI_PTR *PFN_xrEnumerateViewConfigurationViews)(
    XrInstance instance, XrSystemId systemId, XrViewConfigurationType viewConfigurationType,
    uint32_t viewCapacityInput, uint32_t* viewCountOutput, XrViewConfigurationView* views);
typedef XrResult (XRAPI_PTR *PFN_xrGetVulkanInstanceExtensionsKHR)(
    XrInstance instance, XrSystemId systemId, uint32_t bufferCapacityInput, uint32_t* bufferCountOutput, char* buffer);
typedef XrResult (XRAPI_PTR *PFN_xrCreateVulkanInstanceKHR)(
    XrInstance instance, const XrVulkanInstanceCreateInfoKHR* createInfo, VkInstance* vulkanInstance, VkResult* vulkanResult);
typedef XrResult (XRAPI_PTR *PFN_xrGetVulkanDeviceExtensionsKHR)(
    XrInstance instance, XrSystemId systemId, uint32_t bufferCapacityInput, uint32_t* bufferCountOutput, char* buffer);
typedef XrResult (XRAPI_PTR *PFN_xrCreateVulkanDeviceKHR)(
    XrInstance instance, const XrVulkanDeviceCreateInfoKHR* createInfo, VkDevice* vulkanDevice, VkResult* vulkanResult);
typedef XrResult (XRAPI_PTR *PFN_xrCreateSession)(XrInstance instance, const XrSessionCreateInfo* createInfo, XrSession* session);
typedef XrResult (XRAPI_PTR *PFN_xrDestroySession)(XrSession session);
typedef XrResult (XRAPI_PTR *PFN_xrCreateSwapchain)(XrSession session, const XrSwapchainCreateInfo* createInfo, XrSwapchain* swapchain);
typedef XrResult (XRAPI_PTR *PFN_xrDestroySwapchain)(XrSwapchain swapchain);
typedef XrResult (XRAPI_PTR *PFN_xrEnumerateSwapchainImages)(
    XrSwapchain swapchain, uint32_t imageCapacityInput, uint32_t* imageCountOutput, XrSwapchainImageBaseHeader* images);
typedef XrResult (XRAPI_PTR *PFN_xrAcquireSwapchainImage)(
    XrSwapchain swapchain, const XrSwapchainImageAcquireInfo* acquireInfo, uint32_t* index);
typedef XrResult (XRAPI_PTR *PFN_xrWaitSwapchainImage)(XrSwapchain swapchain, const XrSwapchainImageWaitInfo* waitInfo);
typedef XrResult (XRAPI_PTR *PFN_xrReleaseSwapchainImage)(XrSwapchain swapchain, const XrSwapchainImageReleaseInfo* releaseInfo);
typedef XrResult (XRAPI_PTR *PFN_xrEndFrame)(XrSession session, const XrFrameEndInfo* frameEndInfo);
typedef XrResult (XRAPI_PTR *PFN_xrGetFoveationEyeTrackedStateMETA)(
    XrSession session, XrFoveationEyeTrackedStateMETA* foveationState);

/* OpenXR Loader <-> API Layer Negotiation Interface (v1) */
typedef enum XrLoaderInterfaceStructs {
    XR_LOADER_INTERFACE_STRUCT_UNINTIALIZED          = 0,
    XR_LOADER_INTERFACE_STRUCT_LOADER_INFO           = 1,
    XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST     = 2,
    XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST       = 3,
    XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO = 4,
    XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO   = 5,
} XrLoaderInterfaceStructs;

#define XR_CURRENT_LOADER_API_LAYER_VERSION 1u

typedef struct XrNegotiateLoaderInfo {
    XrLoaderInterfaceStructs structType;
    uint32_t                 structVersion;
    size_t                   structSize;
    uint32_t                 minInterfaceVersion;
    uint32_t                 maxInterfaceVersion;
    XrVersion                minApiVersion;
    XrVersion                maxApiVersion;
} XrNegotiateLoaderInfo;

struct XrApiLayerCreateInfo;
typedef XrResult (XRAPI_PTR *PFN_xrCreateApiLayerInstance)(
    const XrInstanceCreateInfo* info, const struct XrApiLayerCreateInfo* apiLayerInfo, XrInstance* instance);

typedef struct XrApiLayerNextInfo {
    XrLoaderInterfaceStructs     structType;
    uint32_t                     structVersion;
    size_t                       structSize;
    char                         layerName[XR_MAX_API_LAYER_NAME_SIZE];
    PFN_xrGetInstanceProcAddr    nextGetInstanceProcAddr;
    PFN_xrCreateApiLayerInstance nextCreateApiLayerInstance;
    struct XrApiLayerNextInfo*   next;
} XrApiLayerNextInfo;

typedef struct XrApiLayerCreateInfo {
    XrLoaderInterfaceStructs structType;
    uint32_t                 structVersion;
    size_t                   structSize;
    void*                    loaderInstance;
    char                     settings_file_location[XR_API_LAYER_MAX_SETTINGS_PATH_SIZE];
    XrApiLayerNextInfo*      nextInfo;
} XrApiLayerCreateInfo;

typedef struct XrNegotiateApiLayerRequest {
    XrLoaderInterfaceStructs     structType;
    uint32_t                     structVersion;
    size_t                       structSize;
    uint32_t                     layerInterfaceVersion;
    XrVersion                    layerApiVersion;
    PFN_xrGetInstanceProcAddr    getInstanceProcAddr;
    PFN_xrCreateApiLayerInstance createApiLayerInstance;
} XrNegotiateApiLayerRequest;

typedef XrResult (XRAPI_PTR *PFN_xrNegotiateLoaderApiLayerInterface)(
    const XrNegotiateLoaderInfo* loaderInfo, const char* apiLayerName, XrNegotiateApiLayerRequest* apiLayerRequest);

/* Telemetry snapshot query exported for benchmarks/diagnostics */
typedef struct SfVrLayerStats {
    uint64_t frames;
    uint64_t npu_eyes;
    uint64_t fallback_eyes;
    double   last_pack_ms;
    double   last_cdsp_ms;
    double   last_unpack_ms;
    double   last_endframe_ms;
} SfVrLayerStats;

#ifdef __cplusplus
}
#endif

#endif /* SF_OPENXR_MIN_H */
