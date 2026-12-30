// Minimal, ABI-exact OpenVR C declarations for the Steam Frame native HUD flyout.
//
// Mirrors the subset of Valve's OpenVR SDK v2.0.10 (BSD-3-Clause, github.com/ValveSoftware/openvr)
// needed to drive IVROverlay / IVRApplications / IVRSettings / IVRCompositor / IVRSystem through the
// C "FnTable:" interfaces exported by libopenvr_api.so, so no SDK download is required to compile.
//
// Interface versions are pinned to the SDK generation shipped with SteamOS 0.5.11 on Steam Frame
// (IVRCompositor_027 / IVROverlay_027 / IVRApplications_007 / IVRSettings_003 / IVRSystem_022). Newer
// SteamVR runtimes keep serving these older FnTables. Method slots are resolved by *name* from the
// ordered tables below (generated from openvr_api.json), and `sf_vr_hud --verify-abi` cross-checks
// them against the runtime's own /opt/steamvr/.../openvr_api.json on device.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace ovr {

typedef uint64_t VROverlayHandle_t;
typedef uint32_t TrackedDeviceIndex_t;

static constexpr VROverlayHandle_t k_ulOverlayHandleInvalid = 0;
static constexpr TrackedDeviceIndex_t k_unTrackedDeviceIndex_Hmd = 0;
static constexpr uint32_t k_unMaxApplicationKeyLength = 128;

enum EVRApplicationType : int32_t {
    VRApplication_Other = 0,
    VRApplication_Scene = 1,
    VRApplication_Overlay = 2,
    VRApplication_Background = 3,
    VRApplication_Utility = 4,
};

enum EVREye : int32_t { Eye_Left = 0, Eye_Right = 1 };

enum ETrackingUniverseOrigin : int32_t {
    TrackingUniverseSeated = 0,
    TrackingUniverseStanding = 1,
    TrackingUniverseRawAndUncalibrated = 2,
};

enum EVROverlayTransformType : int32_t {
    VROverlayTransform_Invalid = -1,
    VROverlayTransform_Absolute = 0,
    VROverlayTransform_TrackedDeviceRelative = 1,
    VROverlayTransform_SystemOverlay = 2,
    VROverlayTransform_TrackedComponent = 3,
    VROverlayTransform_Cursor = 4,
    VROverlayTransform_DashboardTab = 5,
    VROverlayTransform_DashboardThumb = 6,
    VROverlayTransform_Mountable = 7,
    VROverlayTransform_Projection = 8,
    VROverlayTransform_Subview = 9,
};

enum ETextureType : int32_t { TextureType_Invalid = -1, TextureType_Vulkan = 2 };
enum EColorSpace : int32_t { ColorSpace_Auto = 0, ColorSpace_Gamma = 1, ColorSpace_Linear = 2 };

enum EVROverlayInputMethod : int32_t { VROverlayInputMethod_None = 0, VROverlayInputMethod_Mouse = 1 };

enum EVROverlayFlags : int32_t {
    VROverlayFlags_NoDashboardTab = 1 << 3,
    VROverlayFlags_SendVRDiscreteScrollEvents = 1 << 6,
    VROverlayFlags_SortWithNonSceneOverlays = 1 << 14,
    VROverlayFlags_VisibleInDashboard = 1 << 15,
    VROverlayFlags_SendVRSmoothScrollEvents = 1 << 17,
    VROverlayFlags_HideLaserIntersection = 1 << 19,
    VROverlayFlags_EnableClickStabilization = 1 << 27,
};

enum EVROverlayError : int32_t {
    VROverlayError_None = 0,
    VROverlayError_InvalidHandle = 11,
    VROverlayError_KeyInUse = 17,
};

enum EVRApplicationError : int32_t { VRApplicationError_None = 0 };
enum EVRSettingsError : int32_t { VRSettingsError_None = 0 };
enum EVRInitError : int32_t { VRInitError_None = 0 };
enum ETrackedPropertyError : int32_t { TrackedProp_Success = 0 };
enum ETrackedDeviceProperty : int32_t { Prop_DisplayFrequency_Float = 2002 };

enum EVREventType : uint32_t {
    VREvent_None = 0,
    VREvent_IpdChanged = 105,
    VREvent_MouseMove = 300,
    VREvent_MouseButtonDown = 301,
    VREvent_MouseButtonUp = 302,
    VREvent_FocusEnter = 303,
    VREvent_FocusLeave = 304,
    VREvent_ScrollDiscrete = 305,
    VREvent_ScrollSmooth = 309,
    VREvent_SceneApplicationChanged = 404,
    VREvent_OverlayShown = 500,
    VREvent_OverlayHidden = 501,
    VREvent_DashboardActivated = 502,
    VREvent_DashboardDeactivated = 503,
    VREvent_Quit = 700,
    VREvent_ProcessQuit = 701,
    VREvent_DriverRequestedQuit = 704,
    VREvent_ChaperoneUniverseHasChanged = 801,
    VREvent_SeatedZeroPoseReset = 804,
    VREvent_StandingZeroPoseReset = 808,
    VREvent_DashboardSectionSettingChanged = 864,
};

enum EVRMouseButton : uint32_t { VRMouseButton_Left = 1, VRMouseButton_Right = 2, VRMouseButton_Middle = 4 };

struct VkInstance_T;
struct VkPhysicalDevice_T;
struct VkDevice_T;
struct VkQueue_T;

#pragma pack(push, 8)
struct HmdVector2_t { float v[2]; };
struct HmdVector3_t { float v[3]; };
struct HmdMatrix34_t { float m[3][4]; };
struct HmdMatrix44_t { float m[4][4]; };
struct VRTextureBounds_t { float uMin, vMin, uMax, vMax; };

struct VROverlayIntersectionParams_t {
    HmdVector3_t vSource;
    HmdVector3_t vDirection;
    ETrackingUniverseOrigin eOrigin;
};

struct VROverlayIntersectionResults_t {
    HmdVector3_t vPoint;
    HmdVector3_t vNormal;
    HmdVector2_t vUVs;
    float fDistance;
};

struct Texture_t {
    void* handle;  // VRVulkanTextureData_t* for TextureType_Vulkan
    ETextureType eType;
    EColorSpace eColorSpace;
};

struct VRVulkanTextureData_t {
    uint64_t m_nImage;  // VkImage
    VkDevice_T* m_pDevice;
    VkPhysicalDevice_T* m_pPhysicalDevice;
    VkInstance_T* m_pInstance;
    VkQueue_T* m_pQueue;
    uint32_t m_nQueueFamilyIndex;
    uint32_t m_nWidth, m_nHeight, m_nFormat, m_nSampleCount;
};

struct TrackedDevicePose_t {
    HmdMatrix34_t mDeviceToAbsoluteTracking;
    HmdVector3_t vVelocity;
    HmdVector3_t vAngularVelocity;
    int32_t eTrackingResult;
    bool bPoseIsValid;
    bool bDeviceIsConnected;
};

// typedef double vrshared_double on Linux
struct Compositor_CumulativeStats {
    uint32_t m_nPid;
    uint32_t m_nNumFramePresents;
    uint32_t m_nNumDroppedFrames;
    uint32_t m_nNumReprojectedFrames;
    uint32_t m_nNumFramePresentsOnStartup;
    uint32_t m_nNumDroppedFramesOnStartup;
    uint32_t m_nNumReprojectedFramesOnStartup;
    uint32_t m_nNumLoading;
    uint32_t m_nNumFramePresentsLoading;
    uint32_t m_nNumDroppedFramesLoading;
    uint32_t m_nNumReprojectedFramesLoading;
    uint32_t m_nNumTimedOut;
    uint32_t m_nNumFramePresentsTimedOut;
    uint32_t m_nNumDroppedFramesTimedOut;
    uint32_t m_nNumReprojectedFramesTimedOut;
    uint32_t m_nNumFrameSubmits;
    double m_flSumCompositorCPUTimeMS;
    double m_flSumCompositorGPUTimeMS;
    double m_flSumTargetFrameTimes;
    double m_flSumApplicationCPUTimeMS;
    double m_flSumApplicationGPUTimeMS;
    uint32_t m_nNumFramesWithDepth;
};
#pragma pack(pop)

// Compositor_FrameTiming and VREvent_t were "originally defined mis-packed on Linux" and are pack(4) there.
#pragma pack(push, 4)
struct Compositor_FrameTiming {
    uint32_t m_nSize;  // must be set to sizeof(Compositor_FrameTiming)
    uint32_t m_nFrameIndex;
    uint32_t m_nNumFramePresents;
    uint32_t m_nNumMisPresented;
    uint32_t m_nNumDroppedFrames;
    uint32_t m_nReprojectionFlags;
    double m_flSystemTimeInSeconds;
    float m_flPreSubmitGpuMs;
    float m_flPostSubmitGpuMs;
    float m_flTotalRenderGpuMs;
    float m_flCompositorRenderGpuMs;
    float m_flCompositorRenderCpuMs;
    float m_flCompositorIdleCpuMs;
    float m_flClientFrameIntervalMs;
    float m_flPresentCallCpuMs;
    float m_flWaitForPresentCpuMs;
    float m_flSubmitFrameMs;
    float m_flWaitGetPosesCalledMs;
    float m_flNewPosesReadyMs;
    float m_flNewFrameReadyMs;
    float m_flCompositorUpdateStartMs;
    float m_flCompositorUpdateEndMs;
    float m_flCompositorRenderStartMs;
    TrackedDevicePose_t m_HmdPose;
    uint32_t m_nNumVSyncsReadyForUse;
    uint32_t m_nNumVSyncsToFirstView;
};
#pragma pack(pop)

#pragma pack(push, 8)
struct VREvent_Mouse_t {
    float x, y;  // GL space: bottom-left of the texture is (0,0)
    uint32_t button;
    uint32_t cursorIndex;
};

struct VREvent_Scroll_t {
    float xdelta, ydelta;
    uint32_t unused;
    float viewportscale;
    uint32_t cursorIndex;
};

struct VREvent_Process_t {
    uint32_t pid;
    uint32_t oldPid;
    bool bForced;
    bool bConnectionLost;
};

struct VREvent_Overlay_t {
    uint64_t overlayHandle;
    uint64_t devicePath;
    uint64_t memoryBlockId;
    uint32_t cursorIndex;
};

union VREvent_Data_t {
    uint64_t reserved[6];
    VREvent_Mouse_t mouse;
    VREvent_Scroll_t scroll;
    VREvent_Process_t process;
    VREvent_Overlay_t overlay;
};
#pragma pack(pop)

#pragma pack(push, 4)
struct VREvent_t {
    uint32_t eventType;
    TrackedDeviceIndex_t trackedDeviceIndex;
    float eventAgeSeconds;
    VREvent_Data_t data;
};
#pragma pack(pop)

static_assert(sizeof(Texture_t) == 16, "Texture_t ABI");
static_assert(sizeof(VRVulkanTextureData_t) == 64, "VRVulkanTextureData_t ABI");
static_assert(sizeof(TrackedDevicePose_t) == 80, "TrackedDevicePose_t ABI");
static_assert(sizeof(HmdMatrix44_t) == 64, "HmdMatrix44_t ABI");
static_assert(sizeof(VRTextureBounds_t) == 16, "VRTextureBounds_t ABI");
static_assert(sizeof(VROverlayIntersectionParams_t) == 28, "VROverlayIntersectionParams_t ABI");
static_assert(sizeof(VROverlayIntersectionResults_t) == 36, "VROverlayIntersectionResults_t ABI");
static_assert(sizeof(Compositor_FrameTiming) == 184, "Compositor_FrameTiming ABI (Linux pack 4)");
static_assert(offsetof(Compositor_FrameTiming, m_flTotalRenderGpuMs) == 40, "FrameTiming GPU ms offset");
static_assert(sizeof(Compositor_CumulativeStats) == 112, "Compositor_CumulativeStats ABI");
static_assert(offsetof(VREvent_t, data) == 12, "VREvent_t data offset (Linux pack 4)");
static_assert(sizeof(VREvent_t) == 60, "VREvent_t ABI (Linux pack 4)");

// ---- C FnTable function-pointer signatures (no `this`; see openvr_capi.h) ----
namespace fn {
// IVROverlay
typedef EVROverlayError (*CreateOverlay)(const char*, const char*, VROverlayHandle_t*);
typedef EVROverlayError (*CreateDashboardOverlay)(const char*, const char*, VROverlayHandle_t*, VROverlayHandle_t*);
typedef EVROverlayError (*FindOverlay)(const char*, VROverlayHandle_t*);
typedef EVROverlayError (*DestroyOverlay)(VROverlayHandle_t);
typedef EVROverlayError (*SetOverlayAlpha)(VROverlayHandle_t, float);
typedef EVROverlayError (*SetOverlayTexture)(VROverlayHandle_t, const Texture_t*);
typedef EVROverlayError (*SetOverlayFromFile)(VROverlayHandle_t, const char*);
typedef EVROverlayError (*SetOverlayInputMethod)(VROverlayHandle_t, EVROverlayInputMethod);
typedef EVROverlayError (*SetOverlayMouseScale)(VROverlayHandle_t, const HmdVector2_t*);
typedef EVROverlayError (*SetOverlayFlag)(VROverlayHandle_t, EVROverlayFlags, bool);
typedef EVROverlayError (*SetOverlaySortOrder)(VROverlayHandle_t, uint32_t);
typedef EVROverlayError (*SetOverlayWidthInMeters)(VROverlayHandle_t, float);
typedef EVROverlayError (*GetOverlayWidthInMeters)(VROverlayHandle_t, float*);
typedef EVROverlayError (*GetOverlayTexelAspect)(VROverlayHandle_t, float*);
typedef EVROverlayError (*GetOverlayCurvature)(VROverlayHandle_t, float*);
typedef EVROverlayError (*GetOverlayTextureBounds)(VROverlayHandle_t, VRTextureBounds_t*);
typedef EVROverlayError (*GetOverlayTransformType)(VROverlayHandle_t, EVROverlayTransformType*);
typedef EVROverlayError (*GetOverlayTransformAbsolute)(VROverlayHandle_t, ETrackingUniverseOrigin*, HmdMatrix34_t*);
typedef EVROverlayError (*SetOverlayTransformTrackedDeviceRelative)(VROverlayHandle_t, TrackedDeviceIndex_t, const HmdMatrix34_t*);
typedef EVROverlayError (*GetOverlayTransformTrackedDeviceRelative)(VROverlayHandle_t, TrackedDeviceIndex_t*, HmdMatrix34_t*);
typedef EVROverlayError (*GetTransformForOverlayCoordinates)(VROverlayHandle_t, ETrackingUniverseOrigin, HmdVector2_t, HmdMatrix34_t*);
typedef EVROverlayError (*GetOverlayMouseScale)(VROverlayHandle_t, HmdVector2_t*);
typedef bool (*ComputeOverlayIntersection)(VROverlayHandle_t, const VROverlayIntersectionParams_t*, VROverlayIntersectionResults_t*);
typedef EVROverlayError (*GetOverlayTextureSize)(VROverlayHandle_t, uint32_t*, uint32_t*);
typedef uint32_t (*GetOverlayKey)(VROverlayHandle_t, char*, uint32_t, EVROverlayError*);
typedef uint32_t (*GetOverlayRenderingPid)(VROverlayHandle_t);
typedef EVROverlayError (*ShowOverlay)(VROverlayHandle_t);
typedef EVROverlayError (*HideOverlay)(VROverlayHandle_t);
typedef bool (*IsOverlayVisible)(VROverlayHandle_t);
typedef bool (*IsDashboardVisible)();
typedef bool (*PollNextOverlayEvent)(VROverlayHandle_t, VREvent_t*, uint32_t);
typedef const char* (*GetOverlayErrorNameFromEnum)(EVROverlayError);
// IVRApplications
typedef EVRApplicationError (*AddApplicationManifest)(const char*, bool);
typedef EVRApplicationError (*RemoveApplicationManifest)(const char*);
typedef bool (*IsApplicationInstalled)(const char*);
typedef EVRApplicationError (*GetApplicationKeyByProcessId)(uint32_t, char*, uint32_t);
typedef EVRApplicationError (*LaunchApplication)(const char*);
typedef EVRApplicationError (*IdentifyApplication)(uint32_t, const char*);
typedef EVRApplicationError (*SetApplicationAutoLaunch)(const char*, bool);
typedef bool (*GetApplicationAutoLaunch)(const char*);
typedef uint32_t (*GetCurrentSceneProcessId)();
// IVRSettings
typedef void (*SetInt32)(const char*, const char*, int32_t, EVRSettingsError*);
typedef int32_t (*GetInt32)(const char*, const char*, EVRSettingsError*);
typedef float (*GetFloat)(const char*, const char*, EVRSettingsError*);
typedef void (*RemoveKeyInSection)(const char*, const char*, EVRSettingsError*);
// IVRCompositor
typedef bool (*GetFrameTiming)(Compositor_FrameTiming*, uint32_t);
typedef void (*GetCumulativeStats)(Compositor_CumulativeStats*, uint32_t);
typedef uint32_t (*GetVulkanInstanceExtensionsRequired)(char*, uint32_t);
typedef uint32_t (*GetVulkanDeviceExtensionsRequired)(VkPhysicalDevice_T*, char*, uint32_t);
// IVRSystem
typedef HmdMatrix44_t (*GetProjectionMatrix)(EVREye, float, float);
typedef void (*GetProjectionRaw)(EVREye, float*, float*, float*, float*);
typedef HmdMatrix34_t (*GetEyeToHeadTransform)(EVREye);
typedef void (*GetDeviceToAbsoluteTrackingPose)(ETrackingUniverseOrigin, float, TrackedDevicePose_t*, uint32_t);
typedef void (*GetOutputDevice)(uint64_t*, ETextureType, VkInstance_T*);
typedef float (*GetFloatTrackedDeviceProperty)(TrackedDeviceIndex_t, ETrackedDeviceProperty, ETrackedPropertyError*);
typedef bool (*PollNextEvent)(VREvent_t*, uint32_t);
typedef void (*AcknowledgeQuit_Exiting)();
// libopenvr_api.so exports
typedef uint32_t (*VR_InitInternal2)(EVRInitError*, EVRApplicationType, const char*);
typedef uint32_t (*VR_InitInternal)(EVRInitError*, EVRApplicationType);
typedef void (*VR_ShutdownInternal)();
typedef void* (*VR_GetGenericInterface)(const char*, EVRInitError*);
typedef bool (*VR_IsInterfaceVersionValid)(const char*);
}  // namespace fn

// ---- Ordered FnTable method names (OpenVR SDK v2.0.10 openvr_api.json) ----
// IVRSystem_022: 46 methods
inline constexpr const char* kIVRSystemMethods[] = {
    "GetRecommendedRenderTargetSize", "GetProjectionMatrix", "GetProjectionRaw", "ComputeDistortion",
    "GetEyeToHeadTransform", "GetTimeSinceLastVsync", "GetD3D9AdapterIndex", "GetDXGIOutputInfo",
    "GetOutputDevice", "IsDisplayOnDesktop", "SetDisplayVisibility", "GetDeviceToAbsoluteTrackingPose",
    "GetSeatedZeroPoseToStandingAbsoluteTrackingPose", "GetRawZeroPoseToStandingAbsoluteTrackingPose",
    "GetSortedTrackedDeviceIndicesOfClass", "GetTrackedDeviceActivityLevel", "ApplyTransform",
    "GetTrackedDeviceIndexForControllerRole", "GetControllerRoleForTrackedDeviceIndex",
    "GetTrackedDeviceClass", "IsTrackedDeviceConnected", "GetBoolTrackedDeviceProperty",
    "GetFloatTrackedDeviceProperty", "GetInt32TrackedDeviceProperty", "GetUint64TrackedDeviceProperty",
    "GetMatrix34TrackedDeviceProperty", "GetArrayTrackedDeviceProperty", "GetStringTrackedDeviceProperty",
    "GetPropErrorNameFromEnum", "PollNextEvent", "PollNextEventWithPose", "GetEventTypeNameFromEnum",
    "GetHiddenAreaMesh", "GetControllerState", "GetControllerStateWithPose", "TriggerHapticPulse",
    "GetButtonIdNameFromEnum", "GetControllerAxisTypeNameFromEnum", "IsInputAvailable",
    "IsSteamVRDrawingControllers", "ShouldApplicationPause", "ShouldApplicationReduceRenderingWork",
    "PerformFirmwareUpdate", "AcknowledgeQuit_Exiting", "GetAppContainerFilePaths", "GetRuntimeVersion",
};
inline constexpr const char* kIVRSystemVersion = "IVRSystem_022";

// IVRApplications_007: 30 methods
inline constexpr const char* kIVRApplicationsMethods[] = {
    "AddApplicationManifest", "RemoveApplicationManifest", "IsApplicationInstalled", "GetApplicationCount",
    "GetApplicationKeyByIndex", "GetApplicationKeyByProcessId", "LaunchApplication",
    "LaunchTemplateApplication", "LaunchApplicationFromMimeType", "LaunchDashboardOverlay",
    "CancelApplicationLaunch", "IdentifyApplication", "GetApplicationProcessId",
    "GetApplicationsErrorNameFromEnum", "GetApplicationPropertyString", "GetApplicationPropertyBool",
    "GetApplicationPropertyUint64", "SetApplicationAutoLaunch", "GetApplicationAutoLaunch",
    "SetDefaultApplicationForMimeType", "GetDefaultApplicationForMimeType",
    "GetApplicationSupportedMimeTypes", "GetApplicationsThatSupportMimeType", "GetApplicationLaunchArguments",
    "GetStartingApplication", "GetSceneApplicationState", "PerformApplicationPrelaunchCheck",
    "GetSceneApplicationStateNameFromEnum", "LaunchInternalProcess", "GetCurrentSceneProcessId",
};
inline constexpr const char* kIVRApplicationsVersion = "IVRApplications_007";

// IVRSettings_003: 11 methods
inline constexpr const char* kIVRSettingsMethods[] = {
    "GetSettingsErrorNameFromEnum", "SetBool", "SetInt32", "SetFloat", "SetString", "GetBool", "GetInt32",
    "GetFloat", "GetString", "RemoveSection", "RemoveKeyInSection",
};
inline constexpr const char* kIVRSettingsVersion = "IVRSettings_003";

// IVRCompositor_027: 51 methods
inline constexpr const char* kIVRCompositorMethods[] = {
    "SetTrackingSpace", "GetTrackingSpace", "WaitGetPoses", "GetLastPoses",
    "GetLastPoseForTrackedDeviceIndex", "Submit", "ClearLastSubmittedFrame", "PostPresentHandoff",
    "GetFrameTiming", "GetFrameTimings", "GetFrameTimeRemaining", "GetCumulativeStats", "FadeToColor",
    "GetCurrentFadeColor", "FadeGrid", "GetCurrentGridAlpha", "SetSkyboxOverride", "ClearSkyboxOverride",
    "CompositorBringToFront", "CompositorGoToBack", "CompositorQuit", "IsFullscreen",
    "GetCurrentSceneFocusProcess", "GetLastFrameRenderer", "CanRenderScene", "ShowMirrorWindow",
    "HideMirrorWindow", "IsMirrorWindowVisible", "CompositorDumpImages", "ShouldAppRenderWithLowResources",
    "ForceInterleavedReprojectionOn", "ForceReconnectProcess", "SuspendRendering", "GetMirrorTextureD3D11",
    "ReleaseMirrorTextureD3D11", "GetMirrorTextureGL", "ReleaseSharedGLTexture",
    "LockGLSharedTextureForAccess", "UnlockGLSharedTextureForAccess", "GetVulkanInstanceExtensionsRequired",
    "GetVulkanDeviceExtensionsRequired", "SetExplicitTimingMode", "SubmitExplicitTimingData",
    "IsMotionSmoothingEnabled", "IsMotionSmoothingSupported", "IsCurrentSceneFocusAppLoading",
    "SetStageOverride_Async", "ClearStageOverride", "GetCompositorBenchmarkResults",
    "GetLastPosePredictionIDs", "GetPosesForFrame",
};
inline constexpr const char* kIVRCompositorVersion = "IVRCompositor_027";

// IVROverlay_027: 80 methods
inline constexpr const char* kIVROverlayMethods[] = {
    "FindOverlay", "CreateOverlay", "DestroyOverlay", "GetOverlayKey", "GetOverlayName", "SetOverlayName",
    "GetOverlayImageData", "GetOverlayErrorNameFromEnum", "SetOverlayRenderingPid", "GetOverlayRenderingPid",
    "SetOverlayFlag", "GetOverlayFlag", "GetOverlayFlags", "SetOverlayColor", "GetOverlayColor",
    "SetOverlayAlpha", "GetOverlayAlpha", "SetOverlayTexelAspect", "GetOverlayTexelAspect",
    "SetOverlaySortOrder", "GetOverlaySortOrder", "SetOverlayWidthInMeters", "GetOverlayWidthInMeters",
    "SetOverlayCurvature", "GetOverlayCurvature", "SetOverlayPreCurvePitch", "GetOverlayPreCurvePitch",
    "SetOverlayTextureColorSpace", "GetOverlayTextureColorSpace", "SetOverlayTextureBounds",
    "GetOverlayTextureBounds", "GetOverlayTransformType", "SetOverlayTransformAbsolute",
    "GetOverlayTransformAbsolute", "SetOverlayTransformTrackedDeviceRelative",
    "GetOverlayTransformTrackedDeviceRelative", "SetOverlayTransformTrackedDeviceComponent",
    "GetOverlayTransformTrackedDeviceComponent", "SetOverlayTransformCursor", "GetOverlayTransformCursor",
    "SetOverlayTransformProjection", "ShowOverlay", "HideOverlay", "IsOverlayVisible",
    "GetTransformForOverlayCoordinates", "WaitFrameSync", "PollNextOverlayEvent", "GetOverlayInputMethod",
    "SetOverlayInputMethod", "GetOverlayMouseScale", "SetOverlayMouseScale", "ComputeOverlayIntersection",
    "IsHoverTargetOverlay", "SetOverlayIntersectionMask", "TriggerLaserMouseHapticVibration",
    "SetOverlayCursor", "SetOverlayCursorPositionOverride", "ClearOverlayCursorPositionOverride",
    "SetOverlayTexture", "ClearOverlayTexture", "SetOverlayRaw", "SetOverlayFromFile", "GetOverlayTexture",
    "ReleaseNativeOverlayHandle", "GetOverlayTextureSize", "CreateDashboardOverlay", "IsDashboardVisible",
    "IsActiveDashboardOverlay", "SetDashboardOverlaySceneProcess", "GetDashboardOverlaySceneProcess",
    "ShowDashboard", "GetPrimaryDashboardDevice", "ShowKeyboard", "ShowKeyboardForOverlay", "GetKeyboardText",
    "HideKeyboard", "SetKeyboardTransformAbsolute", "SetKeyboardPositionForOverlay", "ShowMessageOverlay",
    "CloseMessageOverlay",
};
inline constexpr const char* kIVROverlayVersion = "IVROverlay_027";

template <size_t N>
constexpr int methodIndex(const char* const (&table)[N], const char* name) {
    for (size_t i = 0; i < N; ++i) {
        const char* a = table[i];
        const char* b = name;
        while (*a && *a == *b) { ++a; ++b; }
        if (*a == *b) return static_cast<int>(i);
    }
    return -1;
}

// Compile-time slot checks for every method the HUD calls.
static_assert(methodIndex(kIVROverlayMethods, "FindOverlay") == 0, "IVROverlay_027 slot");
static_assert(methodIndex(kIVROverlayMethods, "CreateOverlay") == 1, "IVROverlay_027 slot");
static_assert(methodIndex(kIVROverlayMethods, "GetOverlayKey") == 3, "IVROverlay_027 slot");
static_assert(methodIndex(kIVROverlayMethods, "GetOverlayRenderingPid") == 9, "IVROverlay_027 slot");
static_assert(methodIndex(kIVROverlayMethods, "SetOverlayAlpha") == 15, "IVROverlay_027 slot");
static_assert(methodIndex(kIVROverlayMethods, "GetOverlayTexelAspect") == 18, "IVROverlay_027 slot");
static_assert(methodIndex(kIVROverlayMethods, "SetOverlaySortOrder") == 19, "IVROverlay_027 slot");
static_assert(methodIndex(kIVROverlayMethods, "GetOverlayWidthInMeters") == 22, "IVROverlay_027 slot");
static_assert(methodIndex(kIVROverlayMethods, "GetOverlayCurvature") == 24, "IVROverlay_027 slot");
static_assert(methodIndex(kIVROverlayMethods, "GetOverlayTextureBounds") == 30, "IVROverlay_027 slot");
static_assert(methodIndex(kIVROverlayMethods, "GetOverlayTransformType") == 31, "IVROverlay_027 slot");
static_assert(methodIndex(kIVROverlayMethods, "GetOverlayTransformAbsolute") == 33, "IVROverlay_027 slot");
static_assert(methodIndex(kIVROverlayMethods, "SetOverlayTransformTrackedDeviceRelative") == 34, "IVROverlay_027 slot");
static_assert(methodIndex(kIVROverlayMethods, "GetOverlayTransformTrackedDeviceRelative") == 35, "IVROverlay_027 slot");
static_assert(methodIndex(kIVROverlayMethods, "ShowOverlay") == 41, "IVROverlay_027 slot");
static_assert(methodIndex(kIVROverlayMethods, "IsOverlayVisible") == 43, "IVROverlay_027 slot");
static_assert(methodIndex(kIVROverlayMethods, "GetTransformForOverlayCoordinates") == 44, "IVROverlay_027 slot");
static_assert(methodIndex(kIVROverlayMethods, "PollNextOverlayEvent") == 46, "IVROverlay_027 slot");
static_assert(methodIndex(kIVROverlayMethods, "GetOverlayMouseScale") == 49, "IVROverlay_027 slot");
static_assert(methodIndex(kIVROverlayMethods, "ComputeOverlayIntersection") == 51, "IVROverlay_027 slot");
static_assert(methodIndex(kIVROverlayMethods, "SetOverlayTexture") == 58, "IVROverlay_027 slot");
static_assert(methodIndex(kIVROverlayMethods, "GetOverlayTextureSize") == 64, "IVROverlay_027 slot");
static_assert(methodIndex(kIVROverlayMethods, "CreateDashboardOverlay") == 65, "IVROverlay_027 slot");
static_assert(methodIndex(kIVROverlayMethods, "IsDashboardVisible") == 66, "IVROverlay_027 slot");
static_assert(methodIndex(kIVRApplicationsMethods, "GetCurrentSceneProcessId") == 29, "IVRApplications_007 slot");
static_assert(methodIndex(kIVRSettingsMethods, "SetInt32") == 2, "IVRSettings_003 slot");
static_assert(methodIndex(kIVRCompositorMethods, "GetCumulativeStats") == 11, "IVRCompositor_027 slot");
static_assert(methodIndex(kIVRSystemMethods, "GetProjectionMatrix") == 1, "IVRSystem_022 slot");
static_assert(methodIndex(kIVRSystemMethods, "GetProjectionRaw") == 2, "IVRSystem_022 slot");
static_assert(methodIndex(kIVRSystemMethods, "GetEyeToHeadTransform") == 4, "IVRSystem_022 slot");
static_assert(methodIndex(kIVRSystemMethods, "GetDeviceToAbsoluteTrackingPose") == 11, "IVRSystem_022 slot");
static_assert(methodIndex(kIVRSystemMethods, "PollNextEvent") == 29, "IVRSystem_022 slot");

// Resolve a C FnTable slot by method name. `table` is the pointer returned by
// VR_GetGenericInterface("FnTable:<version>").
template <typename Fn, size_t N>
inline Fn fnSlot(void* table, const char* const (&names)[N], const char* name) {
    int idx = methodIndex(names, name);
    if (!table || idx < 0) return nullptr;
    void* p = reinterpret_cast<void**>(table)[idx];
    Fn out;
    static_assert(sizeof(Fn) == sizeof(void*), "function pointer size");
    std::memcpy(&out, &p, sizeof(out));
    return out;
}

}  // namespace ovr
