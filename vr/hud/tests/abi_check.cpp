// Developer ABI cross-check: compiles openvr_min.h side-by-side with Valve's real OpenVR SDK headers
// and asserts identical struct layouts and C FnTable slot offsets. Only built when OPENVR_SDK_INCLUDE
// points at an OpenVR SDK `headers/` directory (e.g. a v2.0.10 checkout); never needed on device.
#include <openvr.h>
#include <openvr_capi.h>

#include "openvr_min.h"

#include <cstdio>

#define SAME_SIZE(a, b) static_assert(sizeof(a) == sizeof(b), #a " size mismatch")
#define SAME_OFF(a, b, m) static_assert(offsetof(a, m) == offsetof(b, m), #a "::" #m " offset mismatch")
#define SLOT(tbl, names, m) \
    static_assert(offsetof(tbl, m) / sizeof(void*) == (size_t)ovr::methodIndex(names, #m), #tbl "::" #m " slot mismatch")

SAME_SIZE(ovr::Texture_t, vr::Texture_t);
SAME_SIZE(ovr::VRVulkanTextureData_t, vr::VRVulkanTextureData_t);
SAME_OFF(ovr::VRVulkanTextureData_t, vr::VRVulkanTextureData_t, m_nQueueFamilyIndex);
SAME_OFF(ovr::VRVulkanTextureData_t, vr::VRVulkanTextureData_t, m_nSampleCount);
SAME_SIZE(ovr::VREvent_t, vr::VREvent_t);
SAME_OFF(ovr::VREvent_t, vr::VREvent_t, data);
SAME_SIZE(ovr::VREvent_Mouse_t, vr::VREvent_Mouse_t);
SAME_SIZE(ovr::VREvent_Scroll_t, vr::VREvent_Scroll_t);
SAME_SIZE(ovr::VREvent_Process_t, vr::VREvent_Process_t);
SAME_SIZE(ovr::VREvent_Overlay_t, vr::VREvent_Overlay_t);
SAME_SIZE(ovr::TrackedDevicePose_t, vr::TrackedDevicePose_t);
SAME_SIZE(ovr::HmdMatrix44_t, vr::HmdMatrix44_t);
SAME_SIZE(ovr::VRTextureBounds_t, vr::VRTextureBounds_t);
SAME_SIZE(ovr::VROverlayIntersectionParams_t, vr::VROverlayIntersectionParams_t);
SAME_OFF(ovr::VROverlayIntersectionParams_t, vr::VROverlayIntersectionParams_t, eOrigin);
SAME_SIZE(ovr::VROverlayIntersectionResults_t, vr::VROverlayIntersectionResults_t);
SAME_OFF(ovr::VROverlayIntersectionResults_t, vr::VROverlayIntersectionResults_t, vUVs);
SAME_OFF(ovr::VROverlayIntersectionResults_t, vr::VROverlayIntersectionResults_t, fDistance);
SAME_SIZE(ovr::Compositor_FrameTiming, vr::Compositor_FrameTiming);
SAME_OFF(ovr::Compositor_FrameTiming, vr::Compositor_FrameTiming, m_flSystemTimeInSeconds);
SAME_OFF(ovr::Compositor_FrameTiming, vr::Compositor_FrameTiming, m_flTotalRenderGpuMs);
SAME_OFF(ovr::Compositor_FrameTiming, vr::Compositor_FrameTiming, m_HmdPose);
SAME_OFF(ovr::Compositor_FrameTiming, vr::Compositor_FrameTiming, m_nNumVSyncsToFirstView);
SAME_SIZE(ovr::Compositor_CumulativeStats, vr::Compositor_CumulativeStats);
SAME_OFF(ovr::Compositor_CumulativeStats, vr::Compositor_CumulativeStats, m_nNumFrameSubmits);
SAME_OFF(ovr::Compositor_CumulativeStats, vr::Compositor_CumulativeStats, m_flSumApplicationGPUTimeMS);
static_assert((int)ovr::VREvent_OverlayShown == (int)vr::VREvent_OverlayShown, "event enum");
static_assert((int)ovr::VREvent_ScrollSmooth == (int)vr::VREvent_ScrollSmooth, "event enum");
static_assert((int)ovr::VREvent_Quit == (int)vr::VREvent_Quit, "event enum");
static_assert((int)ovr::VROverlayFlags_SendVRSmoothScrollEvents == (int)vr::VROverlayFlags_SendVRSmoothScrollEvents, "flag");
static_assert((int)ovr::VROverlayError_KeyInUse == (int)vr::VROverlayError_KeyInUse, "error enum");
static_assert((int)ovr::Prop_DisplayFrequency_Float == (int)vr::Prop_DisplayFrequency_Float, "prop enum");

SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, CreateOverlay);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, CreateDashboardOverlay);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, SetOverlayAlpha);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, SetOverlayTransformTrackedDeviceRelative);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, ShowOverlay);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, SetOverlayTexture);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, SetOverlayFromFile);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, SetOverlayInputMethod);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, SetOverlayMouseScale);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, SetOverlayFlag);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, SetOverlayWidthInMeters);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, HideOverlay);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, IsOverlayVisible);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, IsDashboardVisible);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, PollNextOverlayEvent);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, DestroyOverlay);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, FindOverlay);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, GetOverlayKey);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, GetOverlayRenderingPid);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, GetOverlayTexelAspect);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, GetOverlayWidthInMeters);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, GetOverlayCurvature);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, GetOverlayTextureBounds);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, GetOverlayTransformType);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, GetOverlayTransformAbsolute);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, GetOverlayTransformTrackedDeviceRelative);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, GetTransformForOverlayCoordinates);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, GetOverlayMouseScale);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, ComputeOverlayIntersection);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, GetOverlayTextureSize);
SLOT(VR_IVRSystem_FnTable, ovr::kIVRSystemMethods, GetProjectionMatrix);
SLOT(VR_IVRSystem_FnTable, ovr::kIVRSystemMethods, GetProjectionRaw);
SLOT(VR_IVRSystem_FnTable, ovr::kIVRSystemMethods, GetEyeToHeadTransform);
SLOT(VR_IVRSystem_FnTable, ovr::kIVRSystemMethods, GetDeviceToAbsoluteTrackingPose);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, GetOverlayErrorNameFromEnum);
SLOT(VR_IVROverlay_FnTable, ovr::kIVROverlayMethods, CloseMessageOverlay);
SLOT(VR_IVRApplications_FnTable, ovr::kIVRApplicationsMethods, AddApplicationManifest);
SLOT(VR_IVRApplications_FnTable, ovr::kIVRApplicationsMethods, RemoveApplicationManifest);
SLOT(VR_IVRApplications_FnTable, ovr::kIVRApplicationsMethods, IsApplicationInstalled);
SLOT(VR_IVRApplications_FnTable, ovr::kIVRApplicationsMethods, GetApplicationKeyByProcessId);
SLOT(VR_IVRApplications_FnTable, ovr::kIVRApplicationsMethods, LaunchApplication);
SLOT(VR_IVRApplications_FnTable, ovr::kIVRApplicationsMethods, IdentifyApplication);
SLOT(VR_IVRApplications_FnTable, ovr::kIVRApplicationsMethods, SetApplicationAutoLaunch);
SLOT(VR_IVRApplications_FnTable, ovr::kIVRApplicationsMethods, GetApplicationAutoLaunch);
SLOT(VR_IVRApplications_FnTable, ovr::kIVRApplicationsMethods, GetCurrentSceneProcessId);
SLOT(VR_IVRSettings_FnTable, ovr::kIVRSettingsMethods, SetInt32);
SLOT(VR_IVRSettings_FnTable, ovr::kIVRSettingsMethods, GetInt32);
SLOT(VR_IVRSettings_FnTable, ovr::kIVRSettingsMethods, GetFloat);
SLOT(VR_IVRCompositor_FnTable, ovr::kIVRCompositorMethods, GetFrameTiming);
SLOT(VR_IVRCompositor_FnTable, ovr::kIVRCompositorMethods, GetCumulativeStats);
SLOT(VR_IVRCompositor_FnTable, ovr::kIVRCompositorMethods, GetVulkanInstanceExtensionsRequired);
SLOT(VR_IVRCompositor_FnTable, ovr::kIVRCompositorMethods, GetVulkanDeviceExtensionsRequired);
SLOT(VR_IVRSystem_FnTable, ovr::kIVRSystemMethods, GetOutputDevice);
SLOT(VR_IVRSystem_FnTable, ovr::kIVRSystemMethods, GetFloatTrackedDeviceProperty);
SLOT(VR_IVRSystem_FnTable, ovr::kIVRSystemMethods, PollNextEvent);
SLOT(VR_IVRSystem_FnTable, ovr::kIVRSystemMethods, AcknowledgeQuit_Exiting);
static_assert(sizeof(VR_IVROverlay_FnTable) / sizeof(void*) == sizeof(ovr::kIVROverlayMethods) / sizeof(char*), "IVROverlay count");
static_assert(sizeof(VR_IVRApplications_FnTable) / sizeof(void*) == sizeof(ovr::kIVRApplicationsMethods) / sizeof(char*), "IVRApplications count");
static_assert(sizeof(VR_IVRSettings_FnTable) / sizeof(void*) == sizeof(ovr::kIVRSettingsMethods) / sizeof(char*), "IVRSettings count");
static_assert(sizeof(VR_IVRCompositor_FnTable) / sizeof(void*) == sizeof(ovr::kIVRCompositorMethods) / sizeof(char*), "IVRCompositor count");
static_assert(sizeof(VR_IVRSystem_FnTable) / sizeof(void*) == sizeof(ovr::kIVRSystemMethods) / sizeof(char*), "IVRSystem count");

int main() {
    std::printf("openvr_min.h ABI matches OpenVR SDK headers (%s, %s, %s, %s, %s)\n", ovr::kIVROverlayVersion,
                ovr::kIVRApplicationsVersion, ovr::kIVRSettingsVersion, ovr::kIVRCompositorVersion,
                ovr::kIVRSystemVersion);
    return 0;
}
