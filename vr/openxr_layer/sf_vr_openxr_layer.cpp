/* Steam Frame Zero-Copy Hexagon v75 CDSP OpenXR Upscaling API Layer
 * (Host SteamOS glibc + Lepton Android Bionic arm64-v8a, zero C++ stdlib).
 *
 * Intercepts OpenXR stereo & multiview (arraySize = 1 | 2) projection views:
 *   1. xrEnumerateViewConfigurationViews: scales recommended eye size by 0.5x (1728 -> 864)
 *   2. xrGetVulkan{Instance,Device}ExtensionsKHR / xrCreateVulkan{Instance,Device}KHR
 *   3. xrCreateSession: imports @dsp_service 32 MiB udmabuf from sf_vr_cdspd (0 CPU copy)
 *   4. xrCreateSwapchain: pairs game 864x864x{1,2} VkImages with 1728x1728x{1,2} XrSwapchain
 *   5. xrEndFrame: live hot-reloads SF_VR_LIVE_FILE (split | npu | gpu | nearest) and runs
 *      Adreno pack_eye_s2d4_u8 -> CDSP vr_s2d_u8 -> Adreno unpack_eye_foveated_u8 -> CopyImage.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "../core/config_schema.h"
#include "../core/eye_geometry.h"
#include "../core/gaze_filter.h"
#include "../core/upscale_params.h"
#include "../core/version.h"
#include "../include/openxr_min.h"
#include "../include/sf_vr_proto.h"
#ifndef SF_ANDROID_BIONIC
#include "../include/sf_vr_shared_gaze.h"
#endif
#include "../shaders/sgsr1_calm_gles.h"
#if defined(SF_ENABLE_NPU_PROTOTYPE)
#include "pack_eye_s2d4_u8_spv.h"
#include "unpack_eye_foveated_u8_spv.h"
#endif
#include "upscale_fullscreen_vert_spv.h"
#include "upscale_foveated_frag_spv.h"

#ifdef SF_ANDROID_BIONIC
typedef long ssize_t;
struct timespec { long tv_sec; long tv_nsec; };
struct timeval  { long tv_sec; long tv_usec; };
struct sockaddr { uint16_t sa_family; char sa_data[14]; };
struct sockaddr_un { uint16_t sun_family; char sun_path[108]; };
struct iovec    { void* iov_base; size_t iov_len; };
struct msghdr {
    void*         msg_name;
    int           msg_namelen;
    int           _pad0;
    struct iovec* msg_iov;
    size_t        msg_iovlen;
    void*         msg_control;
    size_t        msg_controllen;
    int           msg_flags;
    int           _pad1;
};
struct cmsghdr {
    size_t cmsg_len;
    int    cmsg_level;
    int    cmsg_type;
};
#define SF_ALIGN(n) (((n) + sizeof(size_t) - 1u) & ~(sizeof(size_t) - 1u))
#define CMSG_SPACE(l) (SF_ALIGN(sizeof(struct cmsghdr)) + SF_ALIGN(l))
#define CMSG_LEN(l)   (SF_ALIGN(sizeof(struct cmsghdr)) + (l))
#define CMSG_DATA(cmsg) (reinterpret_cast<unsigned char*>(cmsg) + SF_ALIGN(sizeof(struct cmsghdr)))
#define CMSG_FIRSTHDR(mhdr) ((mhdr)->msg_controllen >= sizeof(struct cmsghdr) ? reinterpret_cast<struct cmsghdr*>((mhdr)->msg_control) : nullptr)

#define AF_UNIX          1
#define SOCK_STREAM      1
#define SOCK_CLOEXEC     0x80000
#define SOL_SOCKET       1
#define SCM_RIGHTS       1
#define SO_RCVTIMEO      20
#define SO_SNDTIMEO      21
#define MSG_NOSIGNAL     0x4000
#define MSG_CMSG_CLOEXEC 0x40000000
#define O_RDONLY         0
#define O_WRONLY         1
#define O_CREAT          0x40
#define O_TRUNC          0x200
#define O_CLOEXEC        0x80000
#define SEEK_SET         0
#define SEEK_END         2
#define PROT_READ        1
#define MAP_SHARED       1
#define MAP_FAILED       (reinterpret_cast<void*>(-1))
#define CLOCK_MONOTONIC  1
#define ANDROID_LOG_INFO 4

extern "C" {
char*   getenv(const char* name);
int     atoi(const char* s);
int     strcmp(const char* a, const char* b);
int     strncmp(const char* a, const char* b, size_t n);
const char* strstr(const char* haystack, const char* needle);
size_t  strlen(const char* s);
char*   strncpy(char* dst, const char* src, size_t n);
void*   memcpy(void* dst, const void* src, size_t n);
void*   memset(void* dst, int c, size_t n);
int     snprintf(char* str, size_t size, const char* fmt, ...);
int     open(const char* path, int flags, ...);
ssize_t read(int fd, void* buf, size_t count);
ssize_t write(int fd, const void* buf, size_t count);
long    lseek(int fd, long offset, int whence);
void*   mmap(void* addr, size_t length, int prot, int flags, int fd, long offset);
int     munmap(void* addr, size_t length);
int     close(int fd);
int     dup(int oldfd);
int     unlink(const char* path);
int     rename(const char* oldp, const char* newp);
int     socket(int domain, int type, int protocol);
int     connect(int sockfd, const struct sockaddr* addr, uint32_t addrlen);
int     setsockopt(int sockfd, int level, int optname, const void* optval, uint32_t optlen);
ssize_t send(int sockfd, const void* buf, size_t len, int flags);
ssize_t recv(int sockfd, void* buf, size_t len, int flags);
ssize_t recvmsg(int sockfd, struct msghdr* msg, int flags);
int     clock_gettime(int clk_id, struct timespec* tp);
void*   dlopen(const char* filename, int flags);
void*   dlsym(void* handle, const char* symbol);
int     __android_log_print(int prio, const char* tag, const char* fmt, ...);
}
#define SF_RTLD_NOW   2
#define SF_RTLD_LOCAL 0
#define SF_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "SF_VR_UPSCALE", __VA_ARGS__)
#else
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#define SF_RTLD_NOW   RTLD_NOW
#define SF_RTLD_LOCAL RTLD_LOCAL
#define SF_LOGI(...) do { } while (0)
#endif

namespace {

static constexpr uint32_t kMaxInstances   = 4;
static constexpr uint32_t kMaxSessions    = 4;
static constexpr uint32_t kMaxSwapchains  = 32;
static constexpr uint32_t kMaxScImages    = 8;
static constexpr uint32_t kMaxArrayLayers = 2;
static constexpr uint32_t kMaxEndLayers   = 16;
static constexpr uint32_t kMaxProjViews   = 4;

enum DispMode : int32_t {
    DISP_NPU         = SF_DISP_NPU,
    DISP_SPLIT       = SF_DISP_NPU_SPLIT,
    DISP_GPU         = SF_DISP_GPU,
    DISP_NEAREST     = SF_DISP_NEAREST,
    DISP_BILINEAR    = SF_DISP_BILINEAR,
    DISP_FGPU        = SF_DISP_FGPU,
    DISP_FGPU_SPLIT  = SF_DISP_FGPU_SPLIT,
    DISP_SGSR1       = SF_DISP_SGSR1,
    DISP_SGSR1_SPLIT = SF_DISP_SGSR1_SPLIT,
    DISP_OFF         = SF_DISP_OFF,
    DISP_PASSTHRU    = SF_DISP_PASSTHRU,
    DISP_CRISP       = SF_DISP_CRISP,
    DISP_CRISP_SPLIT = SF_DISP_CRISP_SPLIT,
};

enum CompareMode : int32_t {
    COMPARE_NEAREST  = SF_COMPARE_NEAREST,
    COMPARE_CATMULL  = SF_COMPARE_CATMULL,
    COMPARE_BILINEAR = SF_COMPARE_BILINEAR,
    COMPARE_FGPU     = SF_COMPARE_FGPU,
};

struct SpinGuard {
    static volatile char sFlag;
    SpinGuard() {
        while (__atomic_test_and_set(&sFlag, __ATOMIC_ACQUIRE)) { }
    }
    ~SpinGuard() {
        __atomic_clear(&sFlag, __ATOMIC_RELEASE);
    }
};
volatile char SpinGuard::sFlag = 0;

static int32_t minI32(int32_t a, int32_t b) { return a < b ? a : b; }

static uint64_t nowMonoNs() {
    struct timespec ts = {0, 0};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

static double nowMs() {
    return static_cast<double>(nowMonoNs()) * 1e-6;
}

using PushPack      = SfPushPack;
using PushUnpack    = SfPushUnpackCompute;
using PushUpscaleGfx = SfPushUpscaleGfx;

struct InstanceData {
    bool                                    used = false;
    bool                                    active = true;
    bool                                    targetCached = false;
    bool                                    hasMetaEyeTrackedFov = false;
    float                                   renderScale = 0.5f;
    uint32_t                                renderPx = 0;
    uint32_t                                origRecW = 0;
    uint32_t                                origRecH = 0;
    uint32_t                                scaledRecW = 0;
    uint32_t                                scaledRecH = 0;
    XrInstance                              instance = nullptr;
    PFN_xrGetInstanceProcAddr               nextGetProcAddr = nullptr;
    PFN_xrDestroyInstance                   nextDestroyInstance = nullptr;
    PFN_xrEnumerateViewConfigurationViews   nextEnumViews = nullptr;
    PFN_xrGetVulkanInstanceExtensionsKHR    nextGetVkInstExts = nullptr;
    PFN_xrCreateVulkanInstanceKHR           nextCreateVkInst = nullptr;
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
    PFN_xrGetFoveationEyeTrackedStateMETA   nextGetFoveationEyeTrackedState = nullptr;
};

struct GlDispatch {
    bool ready = false;
    void* (*eglGetProcAddress)(const char*) = nullptr;
    void* (*eglGetCurrentContext)(void) = nullptr;
    void* (*eglCreateContext)(void* dpy, void* cfg, void* share, const int32_t* attribs) = nullptr;
    uint32_t (*eglDestroyContext)(void* dpy, void* ctx) = nullptr;
    uint32_t (*eglMakeCurrent)(void* dpy, void* draw, void* read, void* ctx) = nullptr;

    uint32_t (*GetError)(void) = nullptr;
    void (*Flush)(void) = nullptr;
    void (*Finish)(void) = nullptr;
    void (*GetIntegerv)(uint32_t pname, int32_t* data) = nullptr;
    void (*GenTextures)(int32_t n, uint32_t* textures) = nullptr;
    void (*DeleteTextures)(int32_t n, const uint32_t* textures) = nullptr;
    void (*BindTexture)(uint32_t target, uint32_t texture) = nullptr;
    void (*TexParameteri)(uint32_t target, uint32_t pname, int32_t param) = nullptr;
    void (*CreateMemoryObjectsEXT)(int32_t n, uint32_t* memoryObjects) = nullptr;
    void (*DeleteMemoryObjectsEXT)(int32_t n, const uint32_t* memoryObjects) = nullptr;
    void (*MemoryObjectParameterivEXT)(uint32_t memoryObject, uint32_t pname, const int32_t* params) = nullptr;
    void (*ImportMemoryFdEXT)(uint32_t memory, uint64_t size, uint32_t handleType, int32_t fd) = nullptr;
    void (*TexStorageMem2DEXT)(uint32_t target, int32_t levels, uint32_t internalFormat, int32_t width, int32_t height, uint32_t memory, uint64_t offset) = nullptr;
    void (*TexStorageMem3DEXT)(uint32_t target, int32_t levels, uint32_t internalFormat, int32_t width, int32_t height, int32_t depth, uint32_t memory, uint64_t offset) = nullptr;
    void (*CopyImageSubData)(uint32_t srcName, uint32_t srcTarget, int32_t srcLevel, int32_t srcX, int32_t srcY, int32_t srcZ,
                             uint32_t dstName, uint32_t dstTarget, int32_t dstLevel, int32_t dstX, int32_t dstY, int32_t dstZ,
                             int32_t srcWidth, int32_t srcHeight, int32_t srcDepth) = nullptr;
    void (*GenSemaphoresEXT)(int32_t n, uint32_t* semaphores) = nullptr;
    void (*DeleteSemaphoresEXT)(int32_t n, const uint32_t* semaphores) = nullptr;
    void (*ImportSemaphoreFdEXT)(uint32_t semaphore, uint32_t handleType, int32_t fd) = nullptr;
    void (*SignalSemaphoreEXT)(uint32_t semaphore, uint32_t numBufferBarriers, const uint32_t* buffers,
                               uint32_t numTextureBarriers, const uint32_t* textures, const uint32_t* dstLayouts) = nullptr;
    void (*WaitSemaphoreEXT)(uint32_t semaphore, uint32_t numBufferBarriers, const uint32_t* buffers,
                             uint32_t numTextureBarriers, const uint32_t* textures, const uint32_t* srcLayouts) = nullptr;

    // Direct GLES 3.2 zero-copy FBO upscaler entry points
    uint32_t (*CreateShader)(uint32_t type) = nullptr;
    void (*ShaderSource)(uint32_t shader, int32_t count, const char* const* string, const int32_t* length) = nullptr;
    void (*CompileShader)(uint32_t shader) = nullptr;
    void (*GetShaderiv)(uint32_t shader, uint32_t pname, int32_t* params) = nullptr;
    void (*GetShaderInfoLog)(uint32_t shader, int32_t bufSize, int32_t* length, char* infoLog) = nullptr;
    void (*DeleteShader)(uint32_t shader) = nullptr;
    uint32_t (*CreateProgram)(void) = nullptr;
    void (*AttachShader)(uint32_t program, uint32_t shader) = nullptr;
    void (*LinkProgram)(uint32_t program) = nullptr;
    void (*GetProgramiv)(uint32_t program, uint32_t pname, int32_t* params) = nullptr;
    void (*GetProgramInfoLog)(uint32_t program, int32_t bufSize, int32_t* length, char* infoLog) = nullptr;
    void (*DeleteProgram)(uint32_t program) = nullptr;
    void (*UseProgram)(uint32_t program) = nullptr;
    int32_t (*GetUniformLocation)(uint32_t program, const char* name) = nullptr;
    void (*Uniform1i)(int32_t location, int32_t v0) = nullptr;
    void (*Uniform3f)(int32_t location, float v0, float v1, float v2) = nullptr;
    void (*Uniform4f)(int32_t location, float v0, float v1, float v2, float v3) = nullptr;
    void (*Uniform4i)(int32_t location, int32_t v0, int32_t v1, int32_t v2, int32_t v3) = nullptr;
    void (*GenFramebuffers)(int32_t n, uint32_t* framebuffers) = nullptr;
    void (*DeleteFramebuffers)(int32_t n, const uint32_t* framebuffers) = nullptr;
    void (*BindFramebuffer)(uint32_t target, uint32_t framebuffer) = nullptr;
    void (*FramebufferTexture2D)(uint32_t target, uint32_t attachment, uint32_t textarget, uint32_t texture, int32_t level) = nullptr;
    void (*FramebufferTextureLayer)(uint32_t target, uint32_t attachment, uint32_t texture, int32_t level, int32_t layer) = nullptr;
    void (*GenVertexArrays)(int32_t n, uint32_t* arrays) = nullptr;
    void (*DeleteVertexArrays)(int32_t n, const uint32_t* arrays) = nullptr;
    void (*BindVertexArray)(uint32_t array) = nullptr;
    void (*GenSamplers)(int32_t count, uint32_t* samplers) = nullptr;
    void (*DeleteSamplers)(int32_t count, const uint32_t* samplers) = nullptr;
    void (*BindSampler)(uint32_t unit, uint32_t sampler) = nullptr;
    void (*SamplerParameteri)(uint32_t sampler, uint32_t pname, int32_t param) = nullptr;
    void (*Viewport)(int32_t x, int32_t y, int32_t width, int32_t height) = nullptr;
    void (*ActiveTexture)(uint32_t texture) = nullptr;
    void (*DrawArrays)(uint32_t mode, int32_t first, int32_t count) = nullptr;
    void (*Enable)(uint32_t cap) = nullptr;
    void (*Disable)(uint32_t cap) = nullptr;
    uint8_t (*IsEnabled)(uint32_t cap) = nullptr;
    void (*GetBooleanv)(uint32_t pname, uint8_t* data) = nullptr;
    void (*ColorMask)(uint8_t r, uint8_t g, uint8_t b, uint8_t a) = nullptr;
};

struct GlProgUniforms {
    uint32_t prog     = 0;
    int32_t  uLowEye  = -1;
    int32_t  uDims    = -1;
    int32_t  uFlags   = -1;
    int32_t  uSrcRect = -1;
    int32_t  uFov     = -1;
    int32_t  uParams  = -1;
    int32_t  uRow0    = -1;
    int32_t  uRow1    = -1;
    int32_t  uRow2    = -1;
};

static constexpr uint32_t kFrameRing                = 4u;
static constexpr uint32_t kGlTriangles              = 0x0004u;
static constexpr uint32_t kGlCullFace               = 0x0B44u;
static constexpr uint32_t kGlDepthTest              = 0x0B71u;
static constexpr uint32_t kGlStencilTest            = 0x0B90u;
static constexpr uint32_t kGlViewport               = 0x0BA2u;
static constexpr uint32_t kGlBlend                  = 0x0BE2u;
static constexpr uint32_t kGlScissorTest            = 0x0C11u;
static constexpr uint32_t kGlColorWritemask         = 0x0C23u;
static constexpr uint32_t kGlTexture2D              = 0x0DE1u;
static constexpr uint32_t kGlTexture2DArray         = 0x8C1Au;
static constexpr uint32_t kGlTextureBinding2D       = 0x8069u;
static constexpr uint32_t kGlTextureBinding2DArray  = 0x8C1Du;
static constexpr uint32_t kGlTextureMagFilter       = 0x2800u;
static constexpr uint32_t kGlTextureMinFilter       = 0x2801u;
static constexpr uint32_t kGlTextureWrapS           = 0x2802u;
static constexpr uint32_t kGlTextureWrapT           = 0x2803u;
static constexpr uint32_t kGlLinear                 = 0x2601u;
static constexpr uint32_t kGlClampToEdge            = 0x812Fu;
static constexpr uint32_t kGlTexture0               = 0x84C0u;
static constexpr uint32_t kGlActiveTexture          = 0x84E0u;
static constexpr uint32_t kGlVertexArrayBinding     = 0x85B5u;
static constexpr uint32_t kGlSamplerBinding         = 0x8919u;
static constexpr uint32_t kGlFragmentShader         = 0x8B30u;
static constexpr uint32_t kGlVertexShader           = 0x8B31u;
static constexpr uint32_t kGlCompileStatus          = 0x8B81u;
static constexpr uint32_t kGlLinkStatus             = 0x8B82u;
static constexpr uint32_t kGlCurrentProgram         = 0x8B8Du;
static constexpr uint32_t kGlRasterizerDiscard      = 0x8C89u;
static constexpr uint32_t kGlDrawFramebufferBinding = 0x8CA6u;
static constexpr uint32_t kGlDrawFramebuffer        = 0x8CA9u;
static constexpr uint32_t kGlColorAttachment0       = 0x8CE0u;
static constexpr uint32_t kGlRgba8                  = 0x8058u;
static constexpr uint32_t kGlSrgb8Alpha8            = 0x8C43u;
static constexpr uint32_t kGlDedicatedMemObjectExt  = 0x9581u;
static constexpr uint32_t kGlHandleTypeOpaqueFdExt  = 0x9586u;
static constexpr uint32_t kGlLayoutGeneralExt       = 0x958Du;
static constexpr int32_t  kEglContextClientVersion  = 0x3098;
static constexpr int32_t  kEglNone                  = 0x3038;

struct SessionData {
    bool                     used = false;
    bool                     isGles = false;
    bool                     ownsVkDevice = false;
    bool                     hasExtSemaphores = false;
    XrSession                session = nullptr;
    XrInstance               instance = nullptr;
    VkInstance               vkInstance = VK_NULL_HANDLE;
    VkPhysicalDevice         vkPhys = VK_NULL_HANDLE;
    VkDevice                 vkDevice = VK_NULL_HANDLE;
    uint32_t                 queueFamily = 0;
    VkQueue                  vkQueue = VK_NULL_HANDLE;
    PFN_vkGetMemoryFdKHR     pfnGetMemoryFd = nullptr;
    PFN_vkGetSemaphoreFdKHR  pfnGetSemaphoreFd = nullptr;

    void*                    eglDisplay = nullptr;
    void*                    eglConfig = nullptr;
    void*                    eglContext = nullptr;
    void*                    helperEglCtx = nullptr;
    GlDispatch               gl = {};
    bool                     glDirectReady = false;
    bool                     lastUsedGlDirect = false;
    bool                     lastUsedVkDirect = false;
    GlProgUniforms           glProg2D = {};
    GlProgUniforms           glProgArr = {};
    uint32_t                 glLinearSampler = 0;
    void*                    glDirectCtx = nullptr;
    uint32_t                 glDirectFbo = 0;
    uint32_t                 glDirectVao = 0;

    int                      daemonSock = -1;
    int                      dmabufFd = -1;
    uint32_t                 ioBase = 0;
    uint32_t                 ioBytes = 0;
    uint32_t                 inOffset = 0;
    uint32_t                 outOffset = 0;
    bool                     npuReady = false;

    // Live runtime configuration (polled from SF_VR_LIVE_FILE every 250 ms)
    bool                     fullEyeMode = false;
    int32_t                  dispMode = DISP_SGSR1;
    int32_t                  compareMode = COMPARE_BILINEAR;
    bool                     hudOn = false;
    bool                     fxaaOn = true;
    int32_t                  eyeTrackMode = 0; // 0 = off, 1 = live XR_META_foveation_eye_tracked / broker, 2 = synthetic
    float                    synthGazeX = 0.0f;
    float                    synthGazeY = 0.0f;
    SfEyeGeometry            eyeGeom[2] = {};
    SfStereoGazeFilter       gaze = {};
    bool                     gazeForceNeutral = false;
    float                    gazeProtectTanBonus = 0.0f;
    int32_t                  foveatedRoiLowPx = 768;
    float                    sharpness = 0.45f;
    char                     liveFilePath[256] = {};
    char                     telemetryFilePath[256] = {};
    char                     gazeBrokerPath[256] = {};
    double                   lastLivePollMs = 0.0;
    double                   lastReconnectMs = 0.0;
    double                   lastTelemetryMs = 0.0;
    uint64_t                 lastTelemFrames = 0;
    uint32_t                 lastAppW = 0;
    uint32_t                 lastAppH = 0;
    uint32_t                 lastOutW = 0;
    uint32_t                 lastOutH = 0;
    uint32_t                 lastArraySize = 1;
    uint64_t                 lastSubmitImg[2] = {0ULL, 0ULL};
    uint64_t                 submitRingImgs[kMaxScImages] = {};
    uint32_t                 lastSubmitEyeW = 0;
    uint32_t                 lastSubmitEyeH = 0;
    bool                     lastSubmitIsSbs = false;
    bool                     lastSubmitBottomUp = false;

    VkDeviceMemory           importedMem = VK_NULL_HANDLE;
    VkBuffer                 bufIn = VK_NULL_HANDLE;
    VkBuffer                 bufOut = VK_NULL_HANDLE;
    VkSampler                linearSampler = VK_NULL_HANDLE;
    VkShaderModule           modPack = VK_NULL_HANDLE;
    VkShaderModule           modUnpack = VK_NULL_HANDLE;
    VkShaderModule           modGfxVert = VK_NULL_HANDLE;
    VkShaderModule           modGfxFrag = VK_NULL_HANDLE;
    VkDescriptorSetLayout    dslPack = VK_NULL_HANDLE;
    VkDescriptorSetLayout    dslUnpack = VK_NULL_HANDLE;
    VkDescriptorSetLayout    dslGfx = VK_NULL_HANDLE;
    VkPipelineLayout         plPack = VK_NULL_HANDLE;
    VkPipelineLayout         plUnpack = VK_NULL_HANDLE;
    VkPipelineLayout         plGfx = VK_NULL_HANDLE;
    VkPipeline               pipePack = VK_NULL_HANDLE;
    VkPipeline               pipeUnpack = VK_NULL_HANDLE;
    VkDescriptorPool         descPool = VK_NULL_HANDLE;
    VkCommandPool            cmdPool = VK_NULL_HANDLE;
    VkCommandBuffer          cmdBuf = VK_NULL_HANDLE;
    VkCommandBuffer          unpackCmdBufs[kFrameRing][kMaxArrayLayers] = {};
    VkFence                  unpackFences[kFrameRing][kMaxArrayLayers] = {};
    VkQueryPool              gpuTimerPool = VK_NULL_HANDLE;
    float                    gpuTimestampPeriodNs = 0.0f;
    bool                     gpuTimerValid[kFrameRing] = {};
    double                   lastGpuUpscaleMs = 0.0;
    VkFence                  packFence = VK_NULL_HANDLE;
    VkSemaphore              vkSemAppDone[kFrameRing][kMaxArrayLayers] = {};
    VkSemaphore              vkSemUnpackDone[kFrameRing][kMaxArrayLayers] = {};
    uint32_t                 glSemAppDone[kFrameRing][kMaxArrayLayers] = {};
    uint32_t                 glSemUnpackDone[kFrameRing][kMaxArrayLayers] = {};
    uint64_t                 frameRingCounter = 0;
};

struct SwapchainData {
    bool                     used = false;
    XrSwapchain              appHandle = nullptr;    // Real runtime XrSwapchain (lowW x lowH)
    XrSwapchain              compSwapchain = nullptr;// Real runtime XrSwapchain (outW x outH)
    XrSession                session = nullptr;
    bool                     upscaled = false;
    bool                     supportsComputePack = false;
    bool                     computeStagingReady = false;
    bool                     ownsLowVkImages = false;
    uint32_t                 lowW = 0;
    uint32_t                 lowH = 0;
    uint32_t                 outW = 0;
    uint32_t                 outH = 0;
    uint32_t                 arraySize = 1;
    uint32_t                 imgCount = 0;
    uint32_t                 compImgCount = 0;
    uint32_t                 glInternalFormat = 0;
    VkFormat                 appFormat = VK_FORMAT_R8G8B8A8_UNORM;
    VkFormat                 sampleUnormFormat = VK_FORMAT_R8G8B8A8_UNORM;
    bool                     swapRB = false;
    bool                     isSrgb = false;
    uint32_t                 acqQueue[kMaxScImages] = {};
    uint32_t                 acqHead = 0;
    uint32_t                 acqTail = 0;
    uint32_t                 lastReleasedIdx = 0;
    bool                     frameAcquired = false;
    uint32_t                 activeCompIdx = 0;

    VkImage                  stagingOutImg[kMaxArrayLayers] = {};
    VkDeviceMemory           stagingOutMem[kMaxArrayLayers] = {};
    VkImageView              stagingOutView[kMaxArrayLayers] = {};
    uint32_t                 stagingOutGlTex[kMaxArrayLayers] = {};
    uint32_t                 stagingOutGlMem[kMaxArrayLayers] = {};

    VkImage                  lowImages[kMaxScImages] = {};
    VkDeviceMemory           lowMems[kMaxScImages] = {};
    VkImageView              lowViews[kMaxScImages][kMaxArrayLayers] = {};
    VkImageView              gfxLowViews[kMaxScImages][kMaxArrayLayers] = {};
    VkImage                  compImages[kMaxScImages] = {};
    VkImageView              compViews[kMaxScImages][kMaxArrayLayers] = {};
    VkFramebuffer            compFbos[kMaxScImages][kMaxArrayLayers] = {};
    VkRenderPass             gfxRenderPass = VK_NULL_HANDLE;
    VkRenderPass             gfxLoadRenderPass = VK_NULL_HANDLE;
    VkPipeline               gfxPipeline = VK_NULL_HANDLE;
    VkPipeline               gfxLoadPipeline = VK_NULL_HANDLE;
    VkPipeline               pipePeriphBilinear = VK_NULL_HANDLE;
    VkPipeline               pipeFoveaSgsr1 = VK_NULL_HANDLE;
    VkPipeline               pipeFoveaCrisp = VK_NULL_HANDLE;
    VkPipeline               pipeFoveaCatmull = VK_NULL_HANDLE;
    uint32_t                 lowGlTex[kMaxScImages] = {};
    uint32_t                 bridgeLowGlTex[kMaxScImages] = {};
    uint32_t                 lowGlMem[kMaxScImages] = {};
    uint32_t                 compGlTex[kMaxScImages] = {};
    VkDescriptorSet          dsPack[kMaxScImages][kMaxArrayLayers] = {};
    VkDescriptorSet          dsUnpack[kMaxScImages][kMaxArrayLayers] = {};
    VkDescriptorSet          dsGfx[kMaxScImages][kMaxArrayLayers] = {};
};

static InstanceData   gInstances[kMaxInstances];
static SessionData    gSessions[kMaxSessions];
static SwapchainData  gSwapchains[kMaxSwapchains];
static SfVrLayerStats gStats = {};

#ifndef SF_ANDROID_BIONIC
static_assert(kMaxScImages == kSfVrSharedGazeRingSlots, "swapchain ring capacity must match shared gaze ring");
static SfVrSharedGazeState gOxrSharedGaze = {
    kSfVrSharedGazeMagic, 0u, {0.5f, 0.5f}, {0.5f, 0.5f}, 0.30f,
    0u, 0u, kSfVrSharedGazeVersion, 0u, 0ull, 0u, 0u, 0u, {0ull, 0ull}, {}
};

__attribute__((constructor))
static void initOxrSharedGazeEnv() {
    char addrBuf[48] = {};
    sfFormatVrSharedGazeEnv(addrBuf, static_cast<int>(getpid()), &gOxrSharedGaze);
    setenv("SF_VR_GAZE_ADDR", addrBuf, 1);
}

static void publishOxrSwapchainRingOnlyLocked(const SessionData* sd, const uint64_t ring[kSfVrSharedGazeRingSlots]) {
    sfBeginVrSharedGazeWrite(gOxrSharedGaze);
    __atomic_store_n(&gOxrSharedGaze.version, kSfVrSharedGazeVersion, __ATOMIC_RELAXED);
    if (sd) {
        __atomic_store_n(&gOxrSharedGaze.submitImg[0], sd->lastSubmitImg[0], __ATOMIC_RELAXED);
        __atomic_store_n(&gOxrSharedGaze.submitImg[1], sd->lastSubmitImg[1], __ATOMIC_RELAXED);
    }
    for (uint32_t i = 0u; i < kSfVrSharedGazeRingSlots; ++i) {
        __atomic_store_n(&gOxrSharedGaze.submitRingImgs[i], ring[i], __ATOMIC_RELAXED);
    }
    sfEndVrSharedGazeWrite(gOxrSharedGaze);
}

static void rebuildSessionSwapchainRingLocked(XrSession session, SessionData* sd) {
    if (!sd) return;
    uint64_t ring[kSfVrSharedGazeRingSlots] = {};
    uint32_t n = 0u;
    // Pass 1: stereo array (`arraySize >= 2`) or SBS (`lowW >= 1280`) scene color swapchains first
    for (int pass = 0; pass < 2 && n < kSfVrSharedGazeRingSlots; ++pass) {
        for (uint32_t i = 0u; i < kMaxSwapchains && n < kSfVrSharedGazeRingSlots; ++i) {
            const SwapchainData& sc = gSwapchains[i];
            if (!sc.used || sc.session != session || sc.imgCount == 0u) continue;
            if (sc.lowW < 640u || sc.lowH < 640u) continue;
            const bool primaryStereo = (sc.arraySize >= 2u) || (sc.lowW >= sc.lowH * 3u / 2u);
            if ((pass == 0) != primaryStereo) continue;
            for (uint32_t k = 0u; k < sc.imgCount && n < kSfVrSharedGazeRingSlots; ++k) {
                uint64_t h = reinterpret_cast<uint64_t>(sc.lowImages[k]);
                if (h == 0ULL) continue;
                bool dup = false;
                for (uint32_t j = 0u; j < n; ++j) {
                    if (ring[j] == h) { dup = true; break; }
                }
                if (!dup) ring[n++] = h;
            }
        }
    }
    memcpy(sd->submitRingImgs, ring, sizeof(ring));
    publishOxrSwapchainRingOnlyLocked(sd, ring);
}

// Updates ONLY recommended per-eye render dimensions (`eyeRenderW/H`) when changed (already holding `SpinGuard`),
// without clobbering live `eyeTrackActive`, `srcUvX/Y`, `roiRadiusFrac`, or `flags` when UE4 polls `xrEnumerateViewConfigurationViews`!
static void publishOxrRecommendedExtentLocked(uint32_t rw, uint32_t rh) {
    uint16_t ew16 = (rw > 65535u) ? 65535u : static_cast<uint16_t>(rw);
    uint16_t eh16 = (rh > 65535u) ? 65535u : static_cast<uint16_t>(rh);
    if (__atomic_load_n(&gOxrSharedGaze.eyeRenderW, __ATOMIC_RELAXED) == ew16 &&
        __atomic_load_n(&gOxrSharedGaze.eyeRenderH, __ATOMIC_RELAXED) == eh16 &&
        __atomic_load_n(&gOxrSharedGaze.version, __ATOMIC_RELAXED) == kSfVrSharedGazeVersion) {
        return;
    }
    sfBeginVrSharedGazeWrite(gOxrSharedGaze);
    __atomic_store_n(&gOxrSharedGaze.version, kSfVrSharedGazeVersion, __ATOMIC_RELAXED);
    __atomic_store_n(&gOxrSharedGaze.eyeRenderW, ew16, __ATOMIC_RELAXED);
    __atomic_store_n(&gOxrSharedGaze.eyeRenderH, eh16, __ATOMIC_RELAXED);
    sfEndVrSharedGazeWrite(gOxrSharedGaze);
}

static void publishOxrSharedGazeLocked(const InstanceData& id, const SessionData* sd, uint32_t frameIdx) {
    float uvX[2] = {0.5f, 0.5f};
    float uvY[2] = {0.5f, 0.5f};
    float radFrac = 0.28f;
    uint8_t etActive = 0u, etHw = 0u, flags = 0u;
    uint64_t subImg[2] = {0ULL, 0ULL};
    uint64_t ringImgs[kSfVrSharedGazeRingSlots] = {};
    uint32_t rw = id.scaledRecW > 0u ? id.scaledRecW : id.origRecW;
    uint32_t rh = id.scaledRecH > 0u ? id.scaledRecH : id.origRecH;
    if (sd) {
        const bool bottomUp = sd->lastSubmitBottomUp;
        for (int e = 0; e < 2; ++e) {
            float nx = sd->gaze.gazeNdc[e][0];
            float ny = sd->gaze.gazeNdc[e][1];
            if (nx < -1.0f) nx = -1.0f; else if (nx > 1.0f) nx = 1.0f;
            if (ny < -1.0f) ny = -1.0f; else if (ny > 1.0f) ny = 1.0f;
            uvX[e] = 0.5f + 0.5f * nx;
            uvY[e] = bottomUp ? (0.5f + 0.5f * ny) : (0.5f - 0.5f * ny);
        }
        radFrac = (0.5f * static_cast<float>((sd->foveatedRoiLowPx / 4) * 4) * 1.25f) / 1536.0f
                  + ((sd->eyeTrackMode == 1) ? (0.5f * sd->gazeProtectTanBonus) : 0.0f);
        if (radFrac < 0.12f) radFrac = 0.12f;
        if (radFrac > 0.75f) radFrac = 0.75f;
        etActive = sd->gaze.active ? 1u : 0u;
        etHw = sd->gaze.hwValid ? 1u : 0u;
        if (sd->gazeForceNeutral)   flags |= SF_VR_SHARED_GAZE_FLAG_FORCE_NEUTRAL;
        if (sd->lastSubmitIsSbs)    flags |= SF_VR_SHARED_GAZE_FLAG_SBS_ATLAS;
        if (sd->lastSubmitBottomUp) flags |= SF_VR_SHARED_GAZE_FLAG_SUBMIT_BOTTOM_UP;
        subImg[0] = sd->lastSubmitImg[0];
        subImg[1] = sd->lastSubmitImg[1];
        memcpy(ringImgs, sd->submitRingImgs, sizeof(ringImgs));
        if (sd->lastSubmitEyeW > 0u && sd->lastSubmitEyeH > 0u) {
            rw = sd->lastSubmitEyeW;
            rh = sd->lastSubmitEyeH;
        }
    } else {
        flags |= SF_VR_SHARED_GAZE_FLAG_FORCE_NEUTRAL;
    }
    uint16_t ew16 = (rw > 65535u) ? 65535u : static_cast<uint16_t>(rw);
    uint16_t eh16 = (rh > 65535u) ? 65535u : static_cast<uint16_t>(rh);
    uint64_t tsNs = nowMonoNs();

    sfBeginVrSharedGazeWrite(gOxrSharedGaze);
    __atomic_store(&gOxrSharedGaze.srcUvX[0], &uvX[0], __ATOMIC_RELAXED);
    __atomic_store(&gOxrSharedGaze.srcUvX[1], &uvX[1], __ATOMIC_RELAXED);
    __atomic_store(&gOxrSharedGaze.srcUvY[0], &uvY[0], __ATOMIC_RELAXED);
    __atomic_store(&gOxrSharedGaze.srcUvY[1], &uvY[1], __ATOMIC_RELAXED);
    __atomic_store(&gOxrSharedGaze.roiRadiusFrac, &radFrac, __ATOMIC_RELAXED);
    __atomic_store_n(&gOxrSharedGaze.eyeTrackActive, etActive, __ATOMIC_RELAXED);
    __atomic_store_n(&gOxrSharedGaze.eyeTrackHwValid, etHw, __ATOMIC_RELAXED);
    __atomic_store_n(&gOxrSharedGaze.version, kSfVrSharedGazeVersion, __ATOMIC_RELAXED);
    __atomic_store_n(&gOxrSharedGaze.flags, flags, __ATOMIC_RELAXED);
    __atomic_store(&gOxrSharedGaze.sampleMonoNs, &tsNs, __ATOMIC_RELAXED);
    __atomic_store_n(&gOxrSharedGaze.eyeRenderW, ew16, __ATOMIC_RELAXED);
    __atomic_store_n(&gOxrSharedGaze.eyeRenderH, eh16, __ATOMIC_RELAXED);
    __atomic_store_n(&gOxrSharedGaze.frameIndex, frameIdx, __ATOMIC_RELAXED);
    __atomic_store_n(&gOxrSharedGaze.submitImg[0], subImg[0], __ATOMIC_RELAXED);
    __atomic_store_n(&gOxrSharedGaze.submitImg[1], subImg[1], __ATOMIC_RELAXED);
    for (uint32_t i = 0u; i < kSfVrSharedGazeRingSlots; ++i) {
        __atomic_store_n(&gOxrSharedGaze.submitRingImgs[i], ringImgs[i], __ATOMIC_RELAXED);
    }
    sfEndVrSharedGazeWrite(gOxrSharedGaze);
}

static void publishOxrSharedGaze(const InstanceData& id, const SessionData* sd, uint32_t frameIdx) {
    SpinGuard lk;
    publishOxrSharedGazeLocked(id, sd, frameIdx);
}
#endif

static InstanceData* findInstance(XrInstance inst) {
    for (uint32_t i = 0; i < kMaxInstances; i++) {
        if (gInstances[i].used && gInstances[i].instance == inst) return &gInstances[i];
    }
    return nullptr;
}

static SessionData* findSession(XrSession sess) {
    for (uint32_t i = 0; i < kMaxSessions; i++) {
        if (gSessions[i].used && gSessions[i].session == sess) return &gSessions[i];
    }
    return nullptr;
}

static SwapchainData* findSwapchain(XrSwapchain sc) {
    for (uint32_t i = 0; i < kMaxSwapchains; i++) {
        if (gSwapchains[i].used && gSwapchains[i].appHandle == sc) return &gSwapchains[i];
    }
    return nullptr;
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

static void parseModeString(SessionData& sd, const char* val) {
    sfParseDispMode(val, /*allowOpenXrNpu=*/true, /*allowTemporalSgsr2=*/false, sd.dispMode, sd.fullEyeMode);
}

static void parseCompareString(SessionData& sd, const char* val) {
    sd.compareMode = sfParseCompareMode(val);
}

static const char* compareLabel(const SessionData& sd) {
    return sfCompareModeLabel(sd.compareMode);
}

static float parseFloatSimple(const char* s) { return sfParseFloat(s); }

static void pollLiveConfig(SessionData& sd, double now) {
    if (!sd.liveFilePath[0] || (now - sd.lastLivePollMs) < 250.0) return;
    sd.lastLivePollMs = now;
    int fd = open(sd.liveFilePath, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    char buf[512] = {};
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return;
    buf[n] = '\0';

    SfLiveConfig parsed = {};
    sfParseLiveIniBuffer(buf, parsed, /*allowOpenXrNpu=*/true, /*allowTemporalSgsr2=*/false);
    if (parsed.seenMask & SF_SEEN_MODE) {
        sd.dispMode = parsed.dispMode;
        sd.fullEyeMode = parsed.fullEyeMode;
    }
    if (parsed.seenMask & SF_SEEN_COMPARE)   sd.compareMode = parsed.compareMode;
    if (parsed.seenMask & SF_SEEN_ROI)       sd.foveatedRoiLowPx = parsed.roiLowPx;
    if (parsed.seenMask & SF_SEEN_HUD)       sd.hudOn = parsed.hud;
    if (parsed.seenMask & SF_SEEN_FXAA)      sd.fxaaOn = parsed.fxaa;
    if (parsed.seenMask & SF_SEEN_SHARPNESS) sd.sharpness = parsed.sharpness;
    if (parsed.seenMask & SF_SEEN_EYETRACK)  sd.eyeTrackMode = parsed.eyeTrackMode;
    if (parsed.seenMask & SF_SEEN_GAZE_X)    sd.synthGazeX = parsed.synthGazeX;
    if (parsed.seenMask & SF_SEEN_GAZE_Y)    sd.synthGazeY = parsed.synthGazeY;
}

// Lepton container mount compatibility: older Lepton builds mounted Steam logs at /data/steamvr/logs,
// while newer Lepton builds (liblepton/mounting.sh) mount ${STEAMVR_LOGPATH} at its exact host path
// (/home/steamos/.local/share/Steam/logs) and export VR_LOG_PATH. Transparently rewrite legacy
// /data/steamvr/logs/... paths whenever /data/steamvr/logs is absent inside the container!
static void resolveContainerSharedPath(const char* raw, char* out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = '\0';
    if (!raw || !raw[0]) return;
    strncpy(out, raw, cap - 1);
    out[cap - 1] = '\0';

    static constexpr const char* kLegacyPrefix = "/data/steamvr/logs/";
    constexpr size_t kLegacyLen = 19u;
    if (strncmp(raw, kLegacyPrefix, kLegacyLen) != 0) return;

    int testFd = open("/data/steamvr/logs", O_RDONLY | O_CLOEXEC);
    if (testFd >= 0) {
        close(testFd);
        return;
    }

    const char* altBase = getenv("VR_LOG_PATH");
    if (!altBase || !altBase[0]) {
        altBase = "/home/steamos/.local/share/Steam/logs";
    }
    int altFd = open(altBase, O_RDONLY | O_CLOEXEC);
    if (altFd < 0) return;
    close(altFd);

    snprintf(out, cap, "%s/%s", altBase, raw + kLegacyLen);
}

static void readConfiguredRenderTarget(float& outScale, uint32_t& outRenderPx) {
    outScale = 5.0f / 7.0f; // Default milestone: 2160 -> 3024 (Factory Default -> Optical 1:1)
    outRenderPx = 0u;
    const char* envScale = getenv("SF_VR_RENDER_SCALE");
    if (envScale && envScale[0]) {
        float v = sfParseFloat(envScale);
        if (v >= 0.35f && v <= 1.00f) outScale = sfNormalizeRenderScale(v);
    }
    const char* envPx = getenv("SF_VR_RENDER_PX");
    if (envPx && envPx[0]) {
        int px = sfParseInt(envPx);
        if (px >= 256 && px <= 3024) outRenderPx = static_cast<uint32_t>((px / 4) * 4);
    }
    const char* liveEnv = getenv("SF_VR_LIVE_FILE");
    char livePath[256] = {};
    resolveContainerSharedPath(liveEnv, livePath, sizeof(livePath));
    if (livePath[0]) {
        int fd = open(livePath, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            char buf[512] = {};
            ssize_t n = read(fd, buf, sizeof(buf) - 1);
            close(fd);
            if (n > 0) {
                buf[n] = '\0';
                SfLiveConfig parsed = {};
                sfParseLiveIniBuffer(buf, parsed, true, false);
                if (parsed.seenMask & SF_SEEN_SCALE)     outScale = parsed.renderScale;
                if (parsed.seenMask & SF_SEEN_RENDER_PX) outRenderPx = parsed.renderPx;
                if ((parsed.seenMask & SF_SEEN_MODE) && parsed.dispMode == SF_DISP_OFF) {
                    outScale = 1.0f;
                    outRenderPx = 0u;
                }
            }
        }
    }
}

static const char* modeLabel(const SessionData& sd) {
    return sfDispModeLabel(sd.dispMode, sd.fullEyeMode);
}

static void flushTelemetry(SessionData& sd, double now, const SfVrLayerStats& st) {
    if ((now - sd.lastTelemetryMs) < 1000.0) return;
    double dtSec = (sd.lastTelemetryMs > 0.0) ? ((now - sd.lastTelemetryMs) * 1e-3) : 1.0;
    double fps = static_cast<double>(st.frames - sd.lastTelemFrames) / (dtSec > 1e-3 ? dtSec : 1.0);
    sd.lastTelemetryMs = now;
    sd.lastTelemFrames = st.frames;

    SF_LOGI("mode=%s fps=%.1f eye=%ux%u->%ux%u arr=%u et=%d(hw=%d) npu=%llu fb=%llu end=%.2fms",
            modeLabel(sd), fps, sd.lastAppW, sd.lastAppH, sd.lastOutW, sd.lastOutH, sd.lastArraySize,
            sd.gaze.active ? 1 : 0, sd.gaze.hwValid ? 1 : 0,
            static_cast<unsigned long long>(st.npu_eyes),
            static_cast<unsigned long long>(st.fallback_eyes),
            st.last_endframe_ms);

    if (!sd.telemetryFilePath[0]) return;
    char tmpPath[280] = {};
    snprintf(tmpPath, sizeof(tmpPath), "%s.tmp", sd.telemetryFilePath);
    char out[960] = {};
    int len = snprintf(
        out, sizeof(out),
        "{\n"
        "  \"mode\": \"%s\",\n"
        "  \"compare\": \"%s\",\n"
        "  \"roi_low_px\": %d,\n"
        "  \"sharpness\": %.2f,\n"
        "  \"hud\": %s,\n"
        "  \"fxaa\": %s,\n"
        "  \"eyetrack_mode\": %d,\n"
        "  \"eyetrack_active\": %s,\n"
        "  \"eyetrack_hw\": %s,\n"
        "  \"npu_connected\": %s,\n"
        "  \"gles_direct\": %s,\n"
        "  \"vk_direct\": %s,\n"
        "  \"render_scale\": %.4f,\n"
        "  \"app_eye\": [%u, %u],\n"
        "  \"compositor_eye\": [%u, %u],\n"
        "  \"array_size\": %u,\n"
        "  \"fps\": %.2f,\n"
        "  \"frames\": %llu,\n"
        "  \"npu_eyes\": %llu,\n"
        "  \"fallback_eyes\": %llu,\n"
        "  \"last_pack_ms\": %.3f,\n"
        "  \"last_cdsp_ms\": %.3f,\n"
        "  \"last_unpack_ms\": %.3f,\n"
        "  \"last_gpu_upscale_ms\": %.3f,\n"
        "  \"last_endframe_ms\": %.3f\n"
        "}\n",
        modeLabel(sd),
        compareLabel(sd),
        static_cast<int>(sd.foveatedRoiLowPx),
        static_cast<double>(sd.sharpness),
        sd.hudOn ? "true" : "false",
        sd.fxaaOn ? "true" : "false",
        sd.eyeTrackMode,
        sd.gaze.active ? "true" : "false",
        sd.gaze.hwValid ? "true" : "false",
        sd.npuReady ? "true" : "false",
        sd.lastUsedGlDirect ? "true" : "false",
        sd.lastUsedVkDirect ? "true" : "false",
        (sd.lastOutW > 0) ? (static_cast<double>(sd.lastAppW) / static_cast<double>(sd.lastOutW)) : 0.5,
        sd.lastAppW, sd.lastAppH,
        sd.lastOutW, sd.lastOutH,
        sd.lastArraySize,
        fps,
        static_cast<unsigned long long>(st.frames),
        static_cast<unsigned long long>(st.npu_eyes),
        static_cast<unsigned long long>(st.fallback_eyes),
        st.last_pack_ms, st.last_cdsp_ms, st.last_unpack_ms, sd.lastGpuUpscaleMs, st.last_endframe_ms
    );
    if (len <= 0) return;
    int fd = open(tmpPath, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd >= 0) {
        (void)write(fd, out, static_cast<size_t>(len));
        close(fd);
        rename(tmpPath, sd.telemetryFilePath);
    }
}

static bool connectDaemonAndHandshake(SessionData& sd) {
    const char* sockEnv = getenv("SF_VR_DAEMON_SOCK");
    char sockResolved[256] = {};
    resolveContainerSharedPath((sockEnv && sockEnv[0]) ? sockEnv : SF_VR_DEFAULT_SOCK,
                               sockResolved, sizeof(sockResolved));
    const char* sockPath = sockResolved[0] ? sockResolved : SF_VR_DEFAULT_SOCK;

    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return false;

    struct timeval tv = {1, 0};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr = {};
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, sockPath, sizeof(addr.sun_path) - 1);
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
    struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    if (cmsg && cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS &&
        cmsg->cmsg_len >= CMSG_LEN(sizeof(int))) {
        memcpy(&recvFd, CMSG_DATA(cmsg), sizeof(int));
    }
    if (recvFd < 0 || resp.io_bytes < 0x580000u) {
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

static bool initGlesDispatchAndStandaloneVulkan(SessionData& sd) {
    void* libEgl = dlopen("libEGL.so", SF_RTLD_NOW | SF_RTLD_LOCAL);
    if (!libEgl) libEgl = dlopen("libEGL.so.1", SF_RTLD_NOW | SF_RTLD_LOCAL);
    void* libGles = dlopen("libGLESv2.so", SF_RTLD_NOW | SF_RTLD_LOCAL);
    if (!libGles) libGles = dlopen("libGLESv2.so.2", SF_RTLD_NOW | SF_RTLD_LOCAL);
    if (!libEgl || !libGles) {
        SF_LOGI("GLES init failed: libEGL=%p libGLESv2=%p", libEgl, libGles);
        return false;
    }

    auto& g = sd.gl;
    g.eglGetProcAddress    = reinterpret_cast<decltype(g.eglGetProcAddress)>(dlsym(libEgl, "eglGetProcAddress"));
    g.eglGetCurrentContext = reinterpret_cast<decltype(g.eglGetCurrentContext)>(dlsym(libEgl, "eglGetCurrentContext"));
    g.eglCreateContext     = reinterpret_cast<decltype(g.eglCreateContext)>(dlsym(libEgl, "eglCreateContext"));
    g.eglDestroyContext    = reinterpret_cast<decltype(g.eglDestroyContext)>(dlsym(libEgl, "eglDestroyContext"));
    g.eglMakeCurrent       = reinterpret_cast<decltype(g.eglMakeCurrent)>(dlsym(libEgl, "eglMakeCurrent"));
    if (!g.eglGetProcAddress || !g.eglGetCurrentContext || !g.eglCreateContext || !g.eglMakeCurrent) return false;

    auto loadGl = [&](const char* name) -> void* {
        void* p = g.eglGetProcAddress(name);
        if (!p) p = dlsym(libGles, name);
        return p;
    };
    g.GetError                 = reinterpret_cast<decltype(g.GetError)>(loadGl("glGetError"));
    g.Flush                    = reinterpret_cast<decltype(g.Flush)>(loadGl("glFlush"));
    g.Finish                   = reinterpret_cast<decltype(g.Finish)>(loadGl("glFinish"));
    g.GetIntegerv              = reinterpret_cast<decltype(g.GetIntegerv)>(loadGl("glGetIntegerv"));
    g.GenTextures              = reinterpret_cast<decltype(g.GenTextures)>(loadGl("glGenTextures"));
    g.DeleteTextures           = reinterpret_cast<decltype(g.DeleteTextures)>(loadGl("glDeleteTextures"));
    g.BindTexture              = reinterpret_cast<decltype(g.BindTexture)>(loadGl("glBindTexture"));
    g.TexParameteri            = reinterpret_cast<decltype(g.TexParameteri)>(loadGl("glTexParameteri"));
    g.CreateMemoryObjectsEXT   = reinterpret_cast<decltype(g.CreateMemoryObjectsEXT)>(loadGl("glCreateMemoryObjectsEXT"));
    g.DeleteMemoryObjectsEXT   = reinterpret_cast<decltype(g.DeleteMemoryObjectsEXT)>(loadGl("glDeleteMemoryObjectsEXT"));
    g.MemoryObjectParameterivEXT = reinterpret_cast<decltype(g.MemoryObjectParameterivEXT)>(loadGl("glMemoryObjectParameterivEXT"));
    g.ImportMemoryFdEXT        = reinterpret_cast<decltype(g.ImportMemoryFdEXT)>(loadGl("glImportMemoryFdEXT"));
    g.TexStorageMem2DEXT       = reinterpret_cast<decltype(g.TexStorageMem2DEXT)>(loadGl("glTexStorageMem2DEXT"));
    g.TexStorageMem3DEXT       = reinterpret_cast<decltype(g.TexStorageMem3DEXT)>(loadGl("glTexStorageMem3DEXT"));
    g.CopyImageSubData         = reinterpret_cast<decltype(g.CopyImageSubData)>(loadGl("glCopyImageSubData"));
    if (!g.CopyImageSubData) {
        g.CopyImageSubData     = reinterpret_cast<decltype(g.CopyImageSubData)>(loadGl("glCopyImageSubDataEXT"));
    }
    g.GenSemaphoresEXT         = reinterpret_cast<decltype(g.GenSemaphoresEXT)>(loadGl("glGenSemaphoresEXT"));
    g.DeleteSemaphoresEXT      = reinterpret_cast<decltype(g.DeleteSemaphoresEXT)>(loadGl("glDeleteSemaphoresEXT"));
    g.ImportSemaphoreFdEXT     = reinterpret_cast<decltype(g.ImportSemaphoreFdEXT)>(loadGl("glImportSemaphoreFdEXT"));
    g.SignalSemaphoreEXT       = reinterpret_cast<decltype(g.SignalSemaphoreEXT)>(loadGl("glSignalSemaphoreEXT"));
    g.WaitSemaphoreEXT         = reinterpret_cast<decltype(g.WaitSemaphoreEXT)>(loadGl("glWaitSemaphoreEXT"));

    g.CreateShader             = reinterpret_cast<decltype(g.CreateShader)>(loadGl("glCreateShader"));
    g.ShaderSource             = reinterpret_cast<decltype(g.ShaderSource)>(loadGl("glShaderSource"));
    g.CompileShader            = reinterpret_cast<decltype(g.CompileShader)>(loadGl("glCompileShader"));
    g.GetShaderiv              = reinterpret_cast<decltype(g.GetShaderiv)>(loadGl("glGetShaderiv"));
    g.GetShaderInfoLog         = reinterpret_cast<decltype(g.GetShaderInfoLog)>(loadGl("glGetShaderInfoLog"));
    g.DeleteShader             = reinterpret_cast<decltype(g.DeleteShader)>(loadGl("glDeleteShader"));
    g.CreateProgram            = reinterpret_cast<decltype(g.CreateProgram)>(loadGl("glCreateProgram"));
    g.AttachShader             = reinterpret_cast<decltype(g.AttachShader)>(loadGl("glAttachShader"));
    g.LinkProgram              = reinterpret_cast<decltype(g.LinkProgram)>(loadGl("glLinkProgram"));
    g.GetProgramiv             = reinterpret_cast<decltype(g.GetProgramiv)>(loadGl("glGetProgramiv"));
    g.GetProgramInfoLog        = reinterpret_cast<decltype(g.GetProgramInfoLog)>(loadGl("glGetProgramInfoLog"));
    g.DeleteProgram            = reinterpret_cast<decltype(g.DeleteProgram)>(loadGl("glDeleteProgram"));
    g.UseProgram               = reinterpret_cast<decltype(g.UseProgram)>(loadGl("glUseProgram"));
    g.GetUniformLocation       = reinterpret_cast<decltype(g.GetUniformLocation)>(loadGl("glGetUniformLocation"));
    g.Uniform1i                = reinterpret_cast<decltype(g.Uniform1i)>(loadGl("glUniform1i"));
    g.Uniform3f                = reinterpret_cast<decltype(g.Uniform3f)>(loadGl("glUniform3f"));
    g.Uniform4f                = reinterpret_cast<decltype(g.Uniform4f)>(loadGl("glUniform4f"));
    g.Uniform4i                = reinterpret_cast<decltype(g.Uniform4i)>(loadGl("glUniform4i"));
    g.GenFramebuffers          = reinterpret_cast<decltype(g.GenFramebuffers)>(loadGl("glGenFramebuffers"));
    g.DeleteFramebuffers       = reinterpret_cast<decltype(g.DeleteFramebuffers)>(loadGl("glDeleteFramebuffers"));
    g.BindFramebuffer          = reinterpret_cast<decltype(g.BindFramebuffer)>(loadGl("glBindFramebuffer"));
    g.FramebufferTexture2D     = reinterpret_cast<decltype(g.FramebufferTexture2D)>(loadGl("glFramebufferTexture2D"));
    g.FramebufferTextureLayer  = reinterpret_cast<decltype(g.FramebufferTextureLayer)>(loadGl("glFramebufferTextureLayer"));
    g.GenVertexArrays          = reinterpret_cast<decltype(g.GenVertexArrays)>(loadGl("glGenVertexArrays"));
    g.DeleteVertexArrays       = reinterpret_cast<decltype(g.DeleteVertexArrays)>(loadGl("glDeleteVertexArrays"));
    g.BindVertexArray          = reinterpret_cast<decltype(g.BindVertexArray)>(loadGl("glBindVertexArray"));
    g.GenSamplers              = reinterpret_cast<decltype(g.GenSamplers)>(loadGl("glGenSamplers"));
    g.DeleteSamplers           = reinterpret_cast<decltype(g.DeleteSamplers)>(loadGl("glDeleteSamplers"));
    g.BindSampler              = reinterpret_cast<decltype(g.BindSampler)>(loadGl("glBindSampler"));
    g.SamplerParameteri        = reinterpret_cast<decltype(g.SamplerParameteri)>(loadGl("glSamplerParameteri"));
    g.Viewport                 = reinterpret_cast<decltype(g.Viewport)>(loadGl("glViewport"));
    g.ActiveTexture            = reinterpret_cast<decltype(g.ActiveTexture)>(loadGl("glActiveTexture"));
    g.DrawArrays               = reinterpret_cast<decltype(g.DrawArrays)>(loadGl("glDrawArrays"));
    g.Enable                   = reinterpret_cast<decltype(g.Enable)>(loadGl("glEnable"));
    g.Disable                  = reinterpret_cast<decltype(g.Disable)>(loadGl("glDisable"));
    g.IsEnabled                = reinterpret_cast<decltype(g.IsEnabled)>(loadGl("glIsEnabled"));
    g.GetBooleanv              = reinterpret_cast<decltype(g.GetBooleanv)>(loadGl("glGetBooleanv"));
    g.ColorMask                = reinterpret_cast<decltype(g.ColorMask)>(loadGl("glColorMask"));
    if (!g.Finish || !g.Flush || !g.GenTextures || !g.CreateMemoryObjectsEXT ||
        !g.ImportMemoryFdEXT || !g.TexStorageMem2DEXT || !g.TexStorageMem3DEXT || !g.CopyImageSubData) {
        SF_LOGI("GLES init missing required EXT_memory_object / CopyImageSubData entry points");
        return false;
    }
    g.ready = true;

    // Create private Turnip Vulkan 1.1 device for zero-copy OPAQUE_FD <-> GLES + DMA_BUF <-> CDSP
    const char* instExts[] = {
        "VK_KHR_external_memory_capabilities",
        "VK_KHR_external_semaphore_capabilities",
        "VK_KHR_get_physical_device_properties2",
    };
    VkApplicationInfo appInfo = {
        VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "sf-vr-gles-bridge", 1, "sf", 1, VK_API_VERSION_1_1
    };
    VkInstanceCreateInfo ici = {
        VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &appInfo, 0, nullptr, 3, instExts
    };
    if (vkCreateInstance(&ici, nullptr, &sd.vkInstance) != VK_SUCCESS) return false;

    uint32_t gpuCount = 0;
    vkEnumeratePhysicalDevices(sd.vkInstance, &gpuCount, nullptr);
    if (gpuCount == 0) return false;
    VkPhysicalDevice gpus[8] = {};
    if (gpuCount > 8) gpuCount = 8;
    vkEnumeratePhysicalDevices(sd.vkInstance, &gpuCount, gpus);
    sd.vkPhys = gpus[0];
    for (uint32_t i = 0; i < gpuCount; i++) {
        VkPhysicalDeviceProperties props = {};
        vkGetPhysicalDeviceProperties(gpus[i], &props);
        if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ||
            props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
            sd.vkPhys = gpus[i];
            break;
        }
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &prio};
    const char* devExts[] = {
        "VK_KHR_external_memory",
        "VK_KHR_external_memory_fd",
        "VK_EXT_external_memory_dma_buf",
        "VK_KHR_external_semaphore",
        "VK_KHR_external_semaphore_fd",
        "VK_KHR_image_format_list",
    };
    VkDeviceCreateInfo dci = {
        VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, nullptr, 0, 1, &qci, 0, nullptr, 6, devExts, nullptr
    };
    if (vkCreateDevice(sd.vkPhys, &dci, nullptr, &sd.vkDevice) != VK_SUCCESS) return false;
    sd.ownsVkDevice = true;
    sd.queueFamily = 0;
    vkGetDeviceQueue(sd.vkDevice, 0, 0, &sd.vkQueue);
    sd.pfnGetMemoryFd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(
        vkGetDeviceProcAddr(sd.vkDevice, "vkGetMemoryFdKHR")
    );
    sd.pfnGetSemaphoreFd = reinterpret_cast<PFN_vkGetSemaphoreFdKHR>(
        vkGetDeviceProcAddr(sd.vkDevice, "vkGetSemaphoreFdKHR")
    );
    return sd.pfnGetMemoryFd != nullptr;
}

struct GlesContextScope {
    SessionData& sd;
    bool switched = false;
    bool valid = false;

    explicit GlesContextScope(SessionData& s) : sd(s) {
        if (!sd.isGles || !sd.gl.ready) return;
        if (sd.gl.eglGetCurrentContext() != nullptr) {
            valid = true;
            return;
        }
        if (!sd.helperEglCtx && sd.eglDisplay && sd.eglContext) {
            const int32_t att[] = {kEglContextClientVersion, 3, kEglNone};
            sd.helperEglCtx = sd.gl.eglCreateContext(sd.eglDisplay, sd.eglConfig, sd.eglContext, att);
            if (!sd.helperEglCtx) {
                sd.helperEglCtx = sd.gl.eglCreateContext(sd.eglDisplay, nullptr, sd.eglContext, att);
            }
        }
        if (sd.helperEglCtx && sd.gl.eglMakeCurrent(sd.eglDisplay, nullptr, nullptr, sd.helperEglCtx)) {
            switched = true;
            valid = true;
        }
    }
    ~GlesContextScope() {
        if (switched) {
            sd.gl.eglMakeCurrent(sd.eglDisplay, nullptr, nullptr, nullptr);
        }
    }
};

static bool importVkMemToGlesTexture(
    SessionData& sd, VkDeviceMemory vkMem, VkDeviceSize memBytes,
    uint32_t glInternalFmt, uint32_t w, uint32_t h, uint32_t arraySize,
    uint32_t& outGlTex, uint32_t& outGlMem
) {
    if (!sd.pfnGetMemoryFd) return false;
    VkMemoryGetFdInfoKHR fdi = {
        VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, nullptr,
        vkMem, VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT
    };
    int fd = -1;
    if (sd.pfnGetMemoryFd(sd.vkDevice, &fdi, &fd) != VK_SUCCESS || fd < 0) return false;

    uint32_t memObj = 0;
    sd.gl.CreateMemoryObjectsEXT(1, &memObj);
    int32_t ded = 1;
    sd.gl.MemoryObjectParameterivEXT(memObj, kGlDedicatedMemObjectExt, &ded);
    sd.gl.ImportMemoryFdEXT(memObj, memBytes, kGlHandleTypeOpaqueFdExt, fd);

    uint32_t target = (arraySize > 1) ? kGlTexture2DArray : kGlTexture2D;
    uint32_t bindEnum = (arraySize > 1) ? kGlTextureBinding2DArray : kGlTextureBinding2D;
    int32_t prevTex = 0;
    sd.gl.GetIntegerv(bindEnum, &prevTex);

    uint32_t tex = 0;
    sd.gl.GenTextures(1, &tex);
    sd.gl.BindTexture(target, tex);
    if (arraySize > 1) {
        sd.gl.TexStorageMem3DEXT(target, 1, glInternalFmt, static_cast<int32_t>(w), static_cast<int32_t>(h),
                                 static_cast<int32_t>(arraySize), memObj, 0);
    } else {
        sd.gl.TexStorageMem2DEXT(target, 1, glInternalFmt, static_cast<int32_t>(w), static_cast<int32_t>(h),
                                 memObj, 0);
    }
    sd.gl.TexParameteri(target, kGlTextureMinFilter, static_cast<int32_t>(kGlLinear));
    sd.gl.TexParameteri(target, kGlTextureMagFilter, static_cast<int32_t>(kGlLinear));
    sd.gl.BindTexture(target, static_cast<uint32_t>(prevTex));

    outGlTex = tex;
    outGlMem = memObj;
    return true;
}

static bool compileGlUpscaleProg(SessionData& sd, bool useArray, GlProgUniforms& out) {
    auto& g = sd.gl;
    uint32_t vs = g.CreateShader(kGlVertexShader);
    g.ShaderSource(vs, 1, &kSfGlesFullscreenVertSrc, nullptr);
    g.CompileShader(vs);
    int32_t ok = 0;
    g.GetShaderiv(vs, kGlCompileStatus, &ok);
    if (!ok) {
        char log[512] = {};
        if (g.GetShaderInfoLog) g.GetShaderInfoLog(vs, sizeof(log) - 1, nullptr, log);
        SF_LOGI("GLES VS compile failed: %s", log);
        g.DeleteShader(vs);
        return false;
    }

    const char* fsParts[2] = {
        useArray ? "#version 320 es\n#define USE_TEX_ARRAY 1\n" : "#version 320 es\n",
        kSfGlesUpscaleFragBody,
    };
    uint32_t fs = g.CreateShader(kGlFragmentShader);
    g.ShaderSource(fs, 2, fsParts, nullptr);
    g.CompileShader(fs);
    ok = 0;
    g.GetShaderiv(fs, kGlCompileStatus, &ok);
    if (!ok) {
        char log[512] = {};
        if (g.GetShaderInfoLog) g.GetShaderInfoLog(fs, sizeof(log) - 1, nullptr, log);
        SF_LOGI("GLES FS (arr=%d) compile failed: %s", useArray ? 1 : 0, log);
        g.DeleteShader(vs);
        g.DeleteShader(fs);
        return false;
    }

    uint32_t prog = g.CreateProgram();
    g.AttachShader(prog, vs);
    g.AttachShader(prog, fs);
    g.LinkProgram(prog);
    g.DeleteShader(vs);
    g.DeleteShader(fs);
    ok = 0;
    g.GetProgramiv(prog, kGlLinkStatus, &ok);
    if (!ok) {
        char log[512] = {};
        if (g.GetProgramInfoLog) g.GetProgramInfoLog(prog, sizeof(log) - 1, nullptr, log);
        SF_LOGI("GLES prog link failed: %s", log);
        g.DeleteProgram(prog);
        return false;
    }

    out.prog     = prog;
    out.uLowEye  = g.GetUniformLocation(prog, "uLowEye");
    out.uDims    = g.GetUniformLocation(prog, "uDims");
    out.uFlags   = g.GetUniformLocation(prog, "uFlags");
    out.uSrcRect = g.GetUniformLocation(prog, "uSrcRect");
    out.uFov     = g.GetUniformLocation(prog, "uFov");
    out.uParams  = g.GetUniformLocation(prog, "uParams");
    out.uRow0    = g.GetUniformLocation(prog, "uRow0");
    out.uRow1    = g.GetUniformLocation(prog, "uRow1");
    out.uRow2    = g.GetUniformLocation(prog, "uRow2");
    return true;
}

static void initGlesDirectPipeline(SessionData& sd) {
    auto& g = sd.gl;
    if (!sd.isGles || !g.CreateShader || !g.CreateProgram || !g.GenFramebuffers ||
        !g.FramebufferTextureLayer || !g.GenVertexArrays || !g.GenSamplers || !g.DrawArrays) {
        return;
    }
    GlesContextScope glScope(sd);
    if (!glScope.valid) return;

    int32_t prevProg = 0;
    g.GetIntegerv(kGlCurrentProgram, &prevProg);

    if (compileGlUpscaleProg(sd, false, sd.glProg2D) &&
        compileGlUpscaleProg(sd, true, sd.glProgArr)) {
        g.UseProgram(sd.glProg2D.prog);
        g.Uniform1i(sd.glProg2D.uLowEye, 0);
        g.UseProgram(sd.glProgArr.prog);
        g.Uniform1i(sd.glProgArr.uLowEye, 0);
        g.GenSamplers(1, &sd.glLinearSampler);
        if (sd.glLinearSampler) {
            g.SamplerParameteri(sd.glLinearSampler, kGlTextureMinFilter, static_cast<int32_t>(kGlLinear));
            g.SamplerParameteri(sd.glLinearSampler, kGlTextureMagFilter, static_cast<int32_t>(kGlLinear));
            g.SamplerParameteri(sd.glLinearSampler, kGlTextureWrapS, static_cast<int32_t>(kGlClampToEdge));
            g.SamplerParameteri(sd.glLinearSampler, kGlTextureWrapT, static_cast<int32_t>(kGlClampToEdge));
            sd.glDirectReady = true;
        }
    }
    g.UseProgram(static_cast<uint32_t>(prevProg));
    SF_LOGI("Direct GLES 3.2 zero-copy FBO upscaler ready=%d", sd.glDirectReady ? 1 : 0);
}

static bool attachDaemonUdmabuf(SessionData& sd, bool updateExistingSc) {
    if (sd.npuReady || sd.vkDevice == VK_NULL_HANDLE) return sd.npuReady;
    if (sd.daemonSock >= 0) { close(sd.daemonSock); sd.daemonSock = -1; }
    if (sd.dmabufFd >= 0)   { close(sd.dmabufFd);   sd.dmabufFd = -1; }
    if (!connectDaemonAndHandshake(sd)) return false;

    auto pfnGetFdProps = reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(
        vkGetDeviceProcAddr(sd.vkDevice, "vkGetMemoryFdPropertiesKHR"));
    if (!pfnGetFdProps) return false;

    VkMemoryFdPropertiesKHR fdProps = {VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR, nullptr, 0};
    if (pfnGetFdProps(sd.vkDevice, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, sd.dmabufFd, &fdProps) != VK_SUCCESS) {
        return false;
    }

    VkExternalMemoryBufferCreateInfo extBuf = {
        VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, nullptr, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
    };
    VkBufferCreateInfo bInCi = {};
    bInCi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bInCi.pNext = &extBuf;
    bInCi.size = 0x130000u;
    bInCi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;

    VkBufferCreateInfo bOutCi = bInCi;
    bOutCi.size = 0x450000u;

    VkBuffer newIn = VK_NULL_HANDLE, newOut = VK_NULL_HANDLE;
    VkDeviceMemory newMem = VK_NULL_HANDLE;
    if (vkCreateBuffer(sd.vkDevice, &bInCi, nullptr, &newIn) == VK_SUCCESS &&
        vkCreateBuffer(sd.vkDevice, &bOutCi, nullptr, &newOut) == VK_SUCCESS) {
        VkMemoryRequirements reqs = {};
        vkGetBufferMemoryRequirements(sd.vkDevice, newIn, &reqs);
        uint32_t memType = findMemoryType(
            sd.vkPhys, fdProps.memoryTypeBits & reqs.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        int dupFd = dup(sd.dmabufFd);
        if (dupFd >= 0 && memType != UINT32_MAX) {
            VkImportMemoryFdInfoKHR imp = {
                VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, nullptr,
                VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, dupFd
            };
            VkMemoryAllocateInfo mai = {
                VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp, 0x2000000u, memType
            };
            if (vkAllocateMemory(sd.vkDevice, &mai, nullptr, &newMem) == VK_SUCCESS) {
                if (vkBindBufferMemory(sd.vkDevice, newIn, newMem, sd.inOffset) == VK_SUCCESS &&
                    vkBindBufferMemory(sd.vkDevice, newOut, newMem, sd.outOffset) == VK_SUCCESS) {
                    vkDeviceWaitIdle(sd.vkDevice);
                    if (sd.bufIn)       vkDestroyBuffer(sd.vkDevice, sd.bufIn, nullptr);
                    if (sd.bufOut)      vkDestroyBuffer(sd.vkDevice, sd.bufOut, nullptr);
                    if (sd.importedMem) vkFreeMemory(sd.vkDevice, sd.importedMem, nullptr);
                    sd.bufIn = newIn;
                    sd.bufOut = newOut;
                    sd.importedMem = newMem;
                    sd.npuReady = true;

                    if (updateExistingSc) {
                        VkDescriptorBufferInfo dbIn = {sd.bufIn, 0, VK_WHOLE_SIZE};
                        VkDescriptorBufferInfo dbOut = {sd.bufOut, 0, VK_WHOLE_SIZE};
                        SpinGuard lk;
                        for (uint32_t s = 0; s < kMaxSwapchains; s++) {
                            if (!gSwapchains[s].used || !gSwapchains[s].upscaled || !gSwapchains[s].computeStagingReady ||
                                gSwapchains[s].session != sd.session) continue;
                            for (uint32_t i = 0; i < gSwapchains[s].imgCount; i++) {
                                for (uint32_t l = 0; l < gSwapchains[s].arraySize; l++) {
                                    if (!gSwapchains[s].dsPack[i][l] || !gSwapchains[s].dsUnpack[i][l]) continue;
                                    VkWriteDescriptorSet w[2] = {
                                        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, gSwapchains[s].dsPack[i][l], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dbIn, nullptr},
                                        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, gSwapchains[s].dsUnpack[i][l], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dbOut, nullptr},
                                    };
                                    vkUpdateDescriptorSets(sd.vkDevice, 2, w, 0, nullptr);
                                }
                            }
                        }
                        SF_LOGI("Live-reconnected to sf_vr_cdspd daemon! NPU active.");
                    }
                    return true;
                }
            } else {
                close(dupFd);
            }
        } else if (dupFd >= 0) {
            close(dupFd);
        }
    }
    if (newIn)  vkDestroyBuffer(sd.vkDevice, newIn, nullptr);
    if (newOut) vkDestroyBuffer(sd.vkDevice, newOut, nullptr);
    if (newMem) vkFreeMemory(sd.vkDevice, newMem, nullptr);
    return false;
}

static bool initVulkanPipelines(SessionData& sd) {
    if (const char* modeEnv = getenv("SF_VR_MODE"); modeEnv && modeEnv[0]) {
        parseModeString(sd, modeEnv);
    }
    if (const char* cmpEnv = getenv("SF_VR_COMPARE"); cmpEnv && cmpEnv[0]) {
        parseCompareString(sd, cmpEnv);
    }
    if (const char* shEnv = getenv("SF_VR_SHARPNESS"); shEnv && shEnv[0]) {
        float sh = parseFloatSimple(shEnv);
        if (sh >= 0.0f && sh <= 1.5f) sd.sharpness = sh;
    }
    if (const char* hudEnv = getenv("SF_VR_HUD"); hudEnv && hudEnv[0]) {
        sd.hudOn = (atoi(hudEnv) != 0);
    }
    if (const char* roiEnv = getenv("SF_VR_ROI_SIZE"); roiEnv && atoi(roiEnv) >= 128) {
        sd.foveatedRoiLowPx = (atoi(roiEnv) / 4) * 4;
    }
    if (const char* lfEnv = getenv("SF_VR_LIVE_FILE"); lfEnv && lfEnv[0]) {
        resolveContainerSharedPath(lfEnv, sd.liveFilePath, sizeof(sd.liveFilePath));
    }
    if (const char* tfEnv = getenv("SF_VR_TELEMETRY_FILE"); tfEnv && tfEnv[0]) {
        resolveContainerSharedPath(tfEnv, sd.telemetryFilePath, sizeof(sd.telemetryFilePath));
    }
    if (const char* gbEnv = getenv(kSfEnvGazeBrokerFile); gbEnv && gbEnv[0]) {
        resolveContainerSharedPath(gbEnv, sd.gazeBrokerPath, sizeof(sd.gazeBrokerPath));
    } else if (sd.liveFilePath[0]) {
        // Derive sibling gaze_broker.bin in the same shared logs directory as live_<appid>.ini
        const char* slash = nullptr;
        for (const char* p = sd.liveFilePath; *p; ++p) {
            if (*p == '/') slash = p;
        }
        if (slash) {
            size_t dirLen = static_cast<size_t>(slash - sd.liveFilePath + 1);
            if (dirLen + 16 < sizeof(sd.gazeBrokerPath)) {
                memcpy(sd.gazeBrokerPath, sd.liveFilePath, dirLen);
                memcpy(sd.gazeBrokerPath + dirLen, "gaze_broker.bin", 16);
            }
        }
    }
    if (const char* etEnv = getenv("SF_VR_EYETRACK"); etEnv && etEnv[0]) {
        int et = sfParseInt(etEnv);
        sd.eyeTrackMode = (et < 0) ? 0 : ((et > 2) ? 2 : et);
    }
    sd.lastLivePollMs = -1000.0;
    pollLiveConfig(sd, nowMs());

    VkSamplerCreateInfo sampCi = {};
    sampCi.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sampCi.magFilter = VK_FILTER_LINEAR;
    sampCi.minFilter = VK_FILTER_LINEAR;
    sampCi.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampCi.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampCi.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(sd.vkDevice, &sampCi, nullptr, &sd.linearSampler) != VK_SUCCESS) return false;

#if defined(SF_ENABLE_NPU_PROTOTYPE)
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

    VkDescriptorSetLayoutBinding packBindings[2] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dslPackCi = {
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 2, packBindings
    };
    if (vkCreateDescriptorSetLayout(sd.vkDevice, &dslPackCi, nullptr, &sd.dslPack) != VK_SUCCESS) return false;

    VkDescriptorSetLayoutBinding unpackBindings[3] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dslUnpackCi = {
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 3, unpackBindings
    };
    if (vkCreateDescriptorSetLayout(sd.vkDevice, &dslUnpackCi, nullptr, &sd.dslUnpack) != VK_SUCCESS) return false;

    VkPushConstantRange pcrPack = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PushPack)};
    VkPipelineLayoutCreateInfo plPackCi = {
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &sd.dslPack, 1, &pcrPack
    };
    if (vkCreatePipelineLayout(sd.vkDevice, &plPackCi, nullptr, &sd.plPack) != VK_SUCCESS) return false;

    VkPushConstantRange pcrUnpack = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PushUnpack)};
    VkPipelineLayoutCreateInfo plUnpackCi = {
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &sd.dslUnpack, 1, &pcrUnpack
    };
    if (vkCreatePipelineLayout(sd.vkDevice, &plUnpackCi, nullptr, &sd.plUnpack) != VK_SUCCESS) return false;

    VkComputePipelineCreateInfo cpPack = {};
    cpPack.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpPack.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sd.modPack, "main", nullptr};
    cpPack.layout = sd.plPack;
    if (vkCreateComputePipelines(sd.vkDevice, VK_NULL_HANDLE, 1, &cpPack, nullptr, &sd.pipePack) != VK_SUCCESS) return false;

    VkComputePipelineCreateInfo cpUnpack = {};
    cpUnpack.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpUnpack.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sd.modUnpack, "main", nullptr};
    cpUnpack.layout = sd.plUnpack;
    if (vkCreateComputePipelines(sd.vkDevice, VK_NULL_HANDLE, 1, &cpUnpack, nullptr, &sd.pipeUnpack) != VK_SUCCESS) return false;
#endif

    if (!sd.isGles) {
        VkShaderModuleCreateInfo smVert = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(kUpscaleVertSpv), kUpscaleVertSpv};
        VkShaderModuleCreateInfo smFrag = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(kUpscaleFragSpv), kUpscaleFragSpv};
        if (vkCreateShaderModule(sd.vkDevice, &smVert, nullptr, &sd.modGfxVert) == VK_SUCCESS &&
            vkCreateShaderModule(sd.vkDevice, &smFrag, nullptr, &sd.modGfxFrag) == VK_SUCCESS) {
            VkDescriptorSetLayoutBinding gfxBinding = {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
            VkDescriptorSetLayoutCreateInfo dslGfxCi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 1, &gfxBinding};
            if (vkCreateDescriptorSetLayout(sd.vkDevice, &dslGfxCi, nullptr, &sd.dslGfx) == VK_SUCCESS) {
                VkPushConstantRange pcrGfx = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(PushUnpack)};
                VkPipelineLayoutCreateInfo plGfxCi = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &sd.dslGfx, 1, &pcrGfx};
                vkCreatePipelineLayout(sd.vkDevice, &plGfxCi, nullptr, &sd.plGfx);
            }
        }
    }

    VkDescriptorPoolSize poolSizes[3] = {
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 512},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 256},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 256},
    };
    VkDescriptorPoolCreateInfo dpCi = {
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 512, 3, poolSizes
    };
    if (vkCreateDescriptorPool(sd.vkDevice, &dpCi, nullptr, &sd.descPool) != VK_SUCCESS) return false;

    VkCommandPoolCreateInfo cmdPoolCi = {
        VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, sd.queueFamily
    };
    if (vkCreateCommandPool(sd.vkDevice, &cmdPoolCi, nullptr, &sd.cmdPool) != VK_SUCCESS) return false;

    VkCommandBufferAllocateInfo cbAi = {
        VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, sd.cmdPool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1
    };
    if (vkAllocateCommandBuffers(sd.vkDevice, &cbAi, &sd.cmdBuf) != VK_SUCCESS) return false;

    VkFenceCreateInfo unsigFenceCi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
    VkFenceCreateInfo sigFenceCi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, VK_FENCE_CREATE_SIGNALED_BIT};
    if (vkCreateFence(sd.vkDevice, &unsigFenceCi, nullptr, &sd.packFence) != VK_SUCCESS) return false;
    for (uint32_t s = 0; s < kFrameRing; s++) {
        for (uint32_t l = 0; l < kMaxArrayLayers; l++) {
            if (vkAllocateCommandBuffers(sd.vkDevice, &cbAi, &sd.unpackCmdBufs[s][l]) != VK_SUCCESS) return false;
            if (vkCreateFence(sd.vkDevice, &sigFenceCi, nullptr, &sd.unpackFences[s][l]) != VK_SUCCESS) return false;
        }
    }

    if (!sd.isGles && sd.vkPhys != VK_NULL_HANDLE) {
        VkPhysicalDeviceProperties props = {};
        vkGetPhysicalDeviceProperties(sd.vkPhys, &props);
        if (props.limits.timestampComputeAndGraphics && props.limits.timestampPeriod > 0.0f) {
            VkQueryPoolCreateInfo qpCi = {
                VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0,
                VK_QUERY_TYPE_TIMESTAMP, kFrameRing * 2u, 0
            };
            if (vkCreateQueryPool(sd.vkDevice, &qpCi, nullptr, &sd.gpuTimerPool) == VK_SUCCESS) {
                sd.gpuTimestampPeriodNs = props.limits.timestampPeriod;
            }
        }
    }

    if (sd.isGles && sd.pfnGetSemaphoreFd && sd.gl.GenSemaphoresEXT && sd.gl.ImportSemaphoreFdEXT &&
        sd.gl.SignalSemaphoreEXT && sd.gl.WaitSemaphoreEXT) {
        GlesContextScope glScope(sd);
        if (glScope.valid) {
            VkExportSemaphoreCreateInfo esci = {
                VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO, nullptr,
                VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT
            };
            VkSemaphoreCreateInfo sci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &esci, 0};
            bool allSemOk = true;
            for (uint32_t s = 0; s < kFrameRing && allSemOk; s++) {
                for (uint32_t l = 0; l < kMaxArrayLayers && allSemOk; l++) {
                    if (vkCreateSemaphore(sd.vkDevice, &sci, nullptr, &sd.vkSemAppDone[s][l]) != VK_SUCCESS ||
                        vkCreateSemaphore(sd.vkDevice, &sci, nullptr, &sd.vkSemUnpackDone[s][l]) != VK_SUCCESS) {
                        allSemOk = false;
                        break;
                    }
                    int fdApp = -1, fdUnp = -1;
                    VkSemaphoreGetFdInfoKHR fdiApp = {
                        VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR, nullptr,
                        sd.vkSemAppDone[s][l], VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT
                    };
                    VkSemaphoreGetFdInfoKHR fdiUnp = {
                        VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR, nullptr,
                        sd.vkSemUnpackDone[s][l], VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT
                    };
                    if (sd.pfnGetSemaphoreFd(sd.vkDevice, &fdiApp, &fdApp) != VK_SUCCESS ||
                        sd.pfnGetSemaphoreFd(sd.vkDevice, &fdiUnp, &fdUnp) != VK_SUCCESS) {
                        if (fdApp >= 0) close(fdApp);
                        if (fdUnp >= 0) close(fdUnp);
                        allSemOk = false;
                        break;
                    }
                    sd.gl.GenSemaphoresEXT(1, &sd.glSemAppDone[s][l]);
                    sd.gl.GenSemaphoresEXT(1, &sd.glSemUnpackDone[s][l]);
                    sd.gl.ImportSemaphoreFdEXT(sd.glSemAppDone[s][l], kGlHandleTypeOpaqueFdExt, fdApp);
                    sd.gl.ImportSemaphoreFdEXT(sd.glSemUnpackDone[s][l], kGlHandleTypeOpaqueFdExt, fdUnp);
                }
            }
            sd.hasExtSemaphores = allSemOk;
        }
    }

    if (sd.dispMode == DISP_NPU || sd.dispMode == DISP_SPLIT) {
        attachDaemonUdmabuf(sd, false);
    }
    if (sd.isGles) {
        initGlesDirectPipeline(sd);
    }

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

    SF_LOGI("Session initialized: npuReady=%d extSem=%d mode=%s roi=%d",
            sd.npuReady ? 1 : 0, sd.hasExtSemaphores ? 1 : 0, modeLabel(sd), sd.foveatedRoiLowPx);
    return true;
}

static void recordAndSubmitPack(
    SessionData& sd, VkImage lowImg, uint32_t arrayLayer, VkDescriptorSet ds,
    const PushPack& pc, bool transitionFromColorOpt, VkSemaphore waitSem
) {
    vkResetCommandBuffer(sd.cmdBuf, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    vkBeginCommandBuffer(sd.cmdBuf, &bi);

    if (transitionFromColorOpt) {
        VkImageMemoryBarrier toRead = {};
        toRead.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toRead.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        toRead.oldLayout = sd.isGles ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        toRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        toRead.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toRead.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toRead.image = lowImg;
        toRead.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, arrayLayer, 1};
        vkCmdPipelineBarrier(sd.cmdBuf, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &toRead);
    }

    vkCmdBindPipeline(sd.cmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, sd.pipePack);
    vkCmdBindDescriptorSets(sd.cmdBuf, VK_PIPELINE_BIND_POINT_COMPUTE, sd.plPack, 0, 1, &ds, 0, nullptr);
    vkCmdPushConstants(sd.cmdBuf, sd.plPack, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(sd.cmdBuf, static_cast<uint32_t>(pc.bpr), static_cast<uint32_t>((pc.mhIn + 3) / 4), 1);

    VkMemoryBarrier mb = {};
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_MEMORY_READ_BIT;
    vkCmdPipelineBarrier(sd.cmdBuf, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 1, &mb, 0, nullptr, 0, nullptr);
    vkEndCommandBuffer(sd.cmdBuf);

    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    VkSubmitInfo si = {
        VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr,
        waitSem ? 1u : 0u, waitSem ? &waitSem : nullptr, waitSem ? &waitStage : nullptr,
        1, &sd.cmdBuf, 0, nullptr
    };
    if (sd.packFence != VK_NULL_HANDLE) {
        vkQueueSubmit(sd.vkQueue, 1, &si, sd.packFence);
        vkWaitForFences(sd.vkDevice, 1, &sd.packFence, VK_TRUE, UINT64_MAX);
        vkResetFences(sd.vkDevice, 1, &sd.packFence);
    } else {
        vkQueueSubmit(sd.vkQueue, 1, &si, VK_NULL_HANDLE);
        vkQueueWaitIdle(sd.vkQueue);
    }
}

static void recordAndSubmitUnpackAndCopy(
    SessionData& sd, const SwapchainData& sc, VkImage lowImg, VkImage compImg,
    uint32_t arrayLayer, VkDescriptorSet ds, const PushUnpack& pc,
    bool transitionLowToRead, bool copyToCompAndRestore,
    bool useAsyncSem, uint32_t ringSlot, VkSemaphore waitSem
) {
    VkCommandBuffer cb = useAsyncSem ? sd.unpackCmdBufs[ringSlot][arrayLayer] : sd.cmdBuf;
    if (useAsyncSem) {
        vkWaitForFences(sd.vkDevice, 1, &sd.unpackFences[ringSlot][arrayLayer], VK_TRUE, UINT64_MAX);
        vkResetFences(sd.vkDevice, 1, &sd.unpackFences[ringSlot][arrayLayer]);
    }
    vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    vkBeginCommandBuffer(cb, &bi);

    if (transitionLowToRead) {
        VkImageMemoryBarrier lowToRead = {};
        lowToRead.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        lowToRead.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        lowToRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        lowToRead.oldLayout = sd.isGles ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        lowToRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        lowToRead.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        lowToRead.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        lowToRead.image = lowImg;
        lowToRead.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, arrayLayer, 1};
        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &lowToRead);
    }

    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, sd.pipeUnpack);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, sd.plUnpack, 0, 1, &ds, 0, nullptr);
    vkCmdPushConstants(cb, sd.plUnpack, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    bool stripOnly = (pc.modeFlags & kSfCompFlagStripOnly) != 0;
    uint32_t dispW = static_cast<uint32_t>((pc.outW + 15) / 16);
    uint32_t dispH = static_cast<uint32_t>(((stripOnly ? pc.roiOutH : pc.outH) + 7) / 8);
    vkCmdDispatch(cb, dispW, dispH, 1);

    if (copyToCompAndRestore) {
        VkImage stgImg = sc.stagingOutImg[arrayLayer];
        if (sd.isGles) {
            VkImageMemoryBarrier glesPost[2] = {};
            glesPost[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            glesPost[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            glesPost[0].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            glesPost[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            glesPost[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
            glesPost[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            glesPost[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            glesPost[0].image = stgImg;
            glesPost[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

            glesPost[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            glesPost[1].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            glesPost[1].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            glesPost[1].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            glesPost[1].newLayout = VK_IMAGE_LAYOUT_GENERAL;
            glesPost[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            glesPost[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            glesPost[1].image = lowImg;
            glesPost[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, arrayLayer, 1};

            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                 0, 0, nullptr, 0, nullptr, 2, glesPost);
        } else {
            VkImageMemoryBarrier preCopy[2] = {};
            preCopy[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            preCopy[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            preCopy[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            preCopy[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            preCopy[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            preCopy[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            preCopy[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            preCopy[0].image = stgImg;
            preCopy[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

            preCopy[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            preCopy[1].srcAccessMask = 0;
            preCopy[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            preCopy[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            preCopy[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            preCopy[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            preCopy[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            preCopy[1].image = compImg;
            preCopy[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, arrayLayer, 1};

            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 2, preCopy);

            VkImageCopy copyReg = {};
            copyReg.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copyReg.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, arrayLayer, 1};
            copyReg.extent = {sc.outW, sc.outH, 1};
            vkCmdCopyImage(cb,
                           stgImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           compImg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           1, &copyReg);

            VkImageMemoryBarrier postCopy[3] = {};
            postCopy[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            postCopy[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            postCopy[0].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            postCopy[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            postCopy[0].newLayout = VK_IMAGE_LAYOUT_GENERAL;
            postCopy[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            postCopy[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            postCopy[0].image = stgImg;
            postCopy[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

            postCopy[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            postCopy[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            postCopy[1].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_MEMORY_READ_BIT;
            postCopy[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            postCopy[1].newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            postCopy[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            postCopy[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            postCopy[1].image = compImg;
            postCopy[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, arrayLayer, 1};

            postCopy[2].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            postCopy[2].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
            postCopy[2].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            postCopy[2].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            postCopy[2].newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            postCopy[2].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            postCopy[2].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            postCopy[2].image = lowImg;
            postCopy[2].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, arrayLayer, 1};

            vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                 0, 0, nullptr, 0, nullptr, 3, postCopy);
        }
    }
    vkEndCommandBuffer(cb);

    if (useAsyncSem) {
        VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        VkSemaphore sigSem = sd.vkSemUnpackDone[ringSlot][arrayLayer];
        VkSubmitInfo si = {
            VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr,
            waitSem ? 1u : 0u, waitSem ? &waitSem : nullptr, waitSem ? &waitStage : nullptr,
            1, &cb, 1, &sigSem
        };
        vkQueueSubmit(sd.vkQueue, 1, &si, sd.unpackFences[ringSlot][arrayLayer]);

        if (copyToCompAndRestore && sd.gl.ready &&
            sc.stagingOutGlTex[arrayLayer] && sc.compGlTex[sc.activeCompIdx]) {
            uint32_t stgTex = sc.stagingOutGlTex[arrayLayer];
            uint32_t layoutGen = kGlLayoutGeneralExt;
            sd.gl.WaitSemaphoreEXT(sd.glSemUnpackDone[ringSlot][arrayLayer], 0, nullptr, 1, &stgTex, &layoutGen);
            uint32_t dstTarget = (sc.arraySize > 1) ? kGlTexture2DArray : kGlTexture2D;
            sd.gl.CopyImageSubData(
                stgTex, kGlTexture2D, 0, 0, 0, 0,
                sc.compGlTex[sc.activeCompIdx], dstTarget, 0, 0, 0, static_cast<int32_t>(arrayLayer),
                static_cast<int32_t>(sc.outW), static_cast<int32_t>(sc.outH), 1
            );
        }
    } else {
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb, 0, nullptr};
        vkQueueSubmit(sd.vkQueue, 1, &si, VK_NULL_HANDLE);
        vkQueueWaitIdle(sd.vkQueue);

        if (copyToCompAndRestore && sd.isGles && sd.gl.ready &&
            sc.stagingOutGlTex[arrayLayer] && sc.compGlTex[sc.activeCompIdx]) {
            uint32_t dstTarget = (sc.arraySize > 1) ? kGlTexture2DArray : kGlTexture2D;
            sd.gl.CopyImageSubData(
                sc.stagingOutGlTex[arrayLayer], kGlTexture2D, 0, 0, 0, 0,
                sc.compGlTex[sc.activeCompIdx], dstTarget, 0, 0, 0, static_cast<int32_t>(arrayLayer),
                static_cast<int32_t>(sc.outW), static_cast<int32_t>(sc.outH), 1
            );
        }
    }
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

static float tanRad(float x) {
    // 5-term Taylor sin(x)/cos(x) for |x| <= 1.45 rad (~83 deg half-FOV), error < 2e-7
    if (x < -1.45f) x = -1.45f;
    if (x >  1.45f) x =  1.45f;
    float x2 = x * x;
    float x4 = x2 * x2;
    float x6 = x4 * x2;
    float x8 = x4 * x4;
    float s = x * (1.0f - x2 * (1.0f / 6.0f) + x4 * (1.0f / 120.0f) - x6 * (1.0f / 5040.0f) + x8 * (1.0f / 362880.0f));
    float c = 1.0f - x2 * 0.5f + x4 * (1.0f / 24.0f) - x6 * (1.0f / 720.0f) + x8 * (1.0f / 40320.0f);
    return (c > 1e-4f) ? (s / c) : 0.0f;
}

static float invSqrtApprox(float x) {
    if (x <= 1e-12f) return 1.0f;
    union { float f; uint32_t u; } v = {x};
    v.u = 0x5f3759dfu - (v.u >> 1);
    float y = v.f;
    y = y * (1.5f - 0.5f * x * y * y);
    y = y * (1.5f - 0.5f * x * y * y);
    return y;
}

static XrQuaternionf computeCyclopeanQuat(const XrQuaternionf& q0, const XrQuaternionf& q1) {
    float dot = q0.x * q1.x + q0.y * q1.y + q0.z * q1.z + q0.w * q1.w;
    float s = (dot < 0.0f) ? -1.0f : 1.0f;
    XrQuaternionf q = {q0.x + s * q1.x, q0.y + s * q1.y, q0.z + s * q1.z, q0.w + s * q1.w};
    float n2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    if (n2 < 1e-8f) return {0.0f, 0.0f, 0.0f, 1.0f};
    float inv = invSqrtApprox(n2);
    return {q.x * inv, q.y * inv, q.z * inv, q.w * inv};
}

static void computeEyeToHeadMat(const XrQuaternionf& qHead, const XrQuaternionf& qEye, float R[9]) {
    // qRel = conj(qHead) * qEye rotates from Eye space to Cyclopean Head space
    XrQuaternionf a = {-qHead.x, -qHead.y, -qHead.z, qHead.w};
    float n2 = qEye.x * qEye.x + qEye.y * qEye.y + qEye.z * qEye.z + qEye.w * qEye.w;
    if (n2 < 1e-8f) {
        R[0] = 1; R[1] = 0; R[2] = 0;
        R[3] = 0; R[4] = 1; R[5] = 0;
        R[6] = 0; R[7] = 0; R[8] = 1;
        return;
    }
    XrQuaternionf q = {
        a.w * qEye.x + a.x * qEye.w + a.y * qEye.z - a.z * qEye.y,
        a.w * qEye.y - a.x * qEye.z + a.y * qEye.w + a.z * qEye.x,
        a.w * qEye.z + a.x * qEye.y - a.y * qEye.x + a.z * qEye.w,
        a.w * qEye.w - a.x * qEye.x - a.y * qEye.y - a.z * qEye.z,
    };
    float qn2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    float inv = invSqrtApprox(qn2);
    q.x *= inv; q.y *= inv; q.z *= inv; q.w *= inv;

    float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
    float xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
    float wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    R[0] = 1.0f - 2.0f * (yy + zz); R[1] = 2.0f * (xy - wz);        R[2] = 2.0f * (xz + wy);
    R[3] = 2.0f * (xy + wz);        R[4] = 1.0f - 2.0f * (xx + zz); R[5] = 2.0f * (yz - wx);
    R[6] = 2.0f * (xz - wy);        R[7] = 2.0f * (yz + wx);        R[8] = 1.0f - 2.0f * (xx + yy);
}

struct GlesDirectStateGuard {
    SessionData& sd;
    bool active = false;
    int32_t prevDrawFbo = 0;
    int32_t prevProg = 0;
    int32_t prevVao = 0;
    int32_t prevVp[4] = {};
    int32_t prevActTex = 0;
    int32_t prevTex2D = 0;
    int32_t prevTexArr = 0;
    int32_t prevSampler0 = 0;
    uint8_t wasBlend = 0;
    uint8_t wasDepth = 0;
    uint8_t wasStencil = 0;
    uint8_t wasScissor = 0;
    uint8_t wasCull = 0;
    uint8_t wasRastDiscard = 0;
    uint8_t colMask[4] = {1, 1, 1, 1};

    explicit GlesDirectStateGuard(SessionData& s) : sd(s) {}

    void begin() {
        if (active) return;
        auto& g = sd.gl;
        void* curCtx = g.eglGetCurrentContext();
        if (sd.glDirectCtx != curCtx || !sd.glDirectFbo || !sd.glDirectVao) {
            sd.glDirectCtx = curCtx;
            sd.glDirectFbo = 0;
            sd.glDirectVao = 0;
            g.GenFramebuffers(1, &sd.glDirectFbo);
            g.GenVertexArrays(1, &sd.glDirectVao);
        }

        g.GetIntegerv(kGlDrawFramebufferBinding, &prevDrawFbo);
        g.GetIntegerv(kGlCurrentProgram, &prevProg);
        g.GetIntegerv(kGlVertexArrayBinding, &prevVao);
        g.GetIntegerv(kGlViewport, prevVp);
        g.GetIntegerv(kGlActiveTexture, &prevActTex);
        g.ActiveTexture(kGlTexture0);
        g.GetIntegerv(kGlTextureBinding2D, &prevTex2D);
        g.GetIntegerv(kGlTextureBinding2DArray, &prevTexArr);
        g.GetIntegerv(kGlSamplerBinding, &prevSampler0);

        wasBlend       = g.IsEnabled(kGlBlend);
        wasDepth       = g.IsEnabled(kGlDepthTest);
        wasStencil     = g.IsEnabled(kGlStencilTest);
        wasScissor     = g.IsEnabled(kGlScissorTest);
        wasCull        = g.IsEnabled(kGlCullFace);
        wasRastDiscard = g.IsEnabled(kGlRasterizerDiscard);
        g.GetBooleanv(kGlColorWritemask, colMask);

        if (wasBlend)       g.Disable(kGlBlend);
        if (wasDepth)       g.Disable(kGlDepthTest);
        if (wasStencil)     g.Disable(kGlStencilTest);
        if (wasScissor)     g.Disable(kGlScissorTest);
        if (wasCull)        g.Disable(kGlCullFace);
        if (wasRastDiscard) g.Disable(kGlRasterizerDiscard);
        g.ColorMask(1, 1, 1, 1);

        g.BindFramebuffer(kGlDrawFramebuffer, sd.glDirectFbo);
        g.BindVertexArray(sd.glDirectVao);
        g.BindSampler(0, sd.glLinearSampler);
        active = true;
    }

    void end() {
        if (!active) return;
        active = false;
        auto& g = sd.gl;
        g.BindSampler(0, static_cast<uint32_t>(prevSampler0));
        g.BindTexture(kGlTexture2D, static_cast<uint32_t>(prevTex2D));
        g.BindTexture(kGlTexture2DArray, static_cast<uint32_t>(prevTexArr));
        g.ActiveTexture(static_cast<uint32_t>(prevActTex));
        g.BindVertexArray(static_cast<uint32_t>(prevVao));
        g.UseProgram(static_cast<uint32_t>(prevProg));
        g.BindFramebuffer(kGlDrawFramebuffer, static_cast<uint32_t>(prevDrawFbo));
        g.Viewport(prevVp[0], prevVp[1], prevVp[2], prevVp[3]);
        g.ColorMask(colMask[0], colMask[1], colMask[2], colMask[3]);
        if (wasBlend)       g.Enable(kGlBlend);
        if (wasDepth)       g.Enable(kGlDepthTest);
        if (wasStencil)     g.Enable(kGlStencilTest);
        if (wasScissor)     g.Enable(kGlScissorTest);
        if (wasCull)        g.Enable(kGlCullFace);
        if (wasRastDiscard) g.Enable(kGlRasterizerDiscard);
    }

    ~GlesDirectStateGuard() {
        end();
    }
};

static void upscaleOneEyeGlesDirect(
    SessionData& sd, SwapchainData& sc, uint32_t arrayLayer, int32_t effDispMode,
    const XrRect2Di& srcRect, const XrRect2Di& dstRect,
    float gazeTanX, float gazeTanY, bool eyeTrackActive,
    const XrFovf& fov, const float R_eye_to_head[9], double& unpackMsAcc
) {
    double t0 = nowMs();
    if (arrayLayer >= sc.arraySize) arrayLayer = 0;
    uint32_t lowIdx = sc.lastReleasedIdx;
    uint32_t compIdx = sc.activeCompIdx;
    auto& g = sd.gl;

    if (sc.arraySize > 1) {
        g.FramebufferTextureLayer(kGlDrawFramebuffer, kGlColorAttachment0, sc.compGlTex[compIdx], 0, static_cast<int32_t>(arrayLayer));
        g.BindTexture(kGlTexture2DArray, sc.lowGlTex[lowIdx]);
    } else {
        g.FramebufferTexture2D(kGlDrawFramebuffer, kGlColorAttachment0, kGlTexture2D, sc.compGlTex[compIdx], 0);
        g.BindTexture(kGlTexture2D, sc.lowGlTex[lowIdx]);
    }

    const GlProgUniforms& pu = (sc.arraySize > 1) ? sd.glProgArr : sd.glProg2D;
    g.UseProgram(pu.prog);
    g.Viewport(dstRect.offset.x, dstRect.offset.y, dstRect.extent.width, dstRect.extent.height);

    float tL = tanRad(fov.angleLeft);
    float tR = tanRad(fov.angleRight);
    float tD = tanRad(fov.angleDown);
    float tU = tanRad(fov.angleUp);
    if (tR - tL < 1e-3f) { tL = -1.0f; tR = 1.0f; }
    if (tU - tD < 1e-3f) { tD = -1.0f; tU = 1.0f; }

    int32_t eyeInW = (srcRect.extent.width > 0) ? srcRect.extent.width : static_cast<int32_t>(sc.lowW);
    int32_t eyeInH = (srcRect.extent.height > 0) ? srcRect.extent.height : static_cast<int32_t>(sc.lowH);
    bool hasSubrect = (srcRect.offset.x != 0 || srcRect.offset.y != 0 ||
                       eyeInW != static_cast<int32_t>(sc.lowW) || eyeInH != static_cast<int32_t>(sc.lowH));

    int32_t roiLowW = minI32(sd.foveatedRoiLowPx, eyeInW);
    roiLowW = (roiLowW / 4) * 4;
    float roiHalfTan = 0.42f * (static_cast<float>(roiLowW) / static_cast<float>(eyeInW > 0 ? eyeInW : 1)) * (tR - tL)
                       + ((sd.eyeTrackMode == 1) ? sd.gazeProtectTanBonus : 0.0f);

    int32_t baseFlags = (effDispMode & 15) |
                        (sd.hudOn ? kSfGfxFlagHud : 0) |
                        (sc.swapRB ? kSfGfxFlagSwapRB : 0) |
                        ((sd.compareMode & 3) << kSfGfxFlagCompareShift) |
                        (hasSubrect ? kSfGfxFlagSubrect : 0) |
                        (sd.fxaaOn ? kSfGfxFlagFxaa : 0) |
                        (eyeTrackActive ? kSfGfxFlagEyeTracked : 0);

    int32_t dstOffX = (dstRect.offset.x > 0) ? dstRect.offset.x : 0;
    int32_t dstOffY = (dstRect.offset.y > 0) ? dstRect.offset.y : 0;
    int32_t dstOffPacked = (dstOffX & 0xFFFF) | ((dstOffY & 0xFFFF) << 16);

    g.Uniform4i(pu.uDims, static_cast<int32_t>(sc.lowW), static_cast<int32_t>(sc.lowH),
                dstRect.extent.width, dstRect.extent.height);
    g.Uniform4i(pu.uFlags, baseFlags, static_cast<int32_t>(arrayLayer), sc.isSrgb ? 1 : 0, dstOffPacked);
    if (pu.uSrcRect >= 0) {
        g.Uniform4i(pu.uSrcRect, srcRect.offset.x, srcRect.offset.y, eyeInW, eyeInH);
    }
    g.Uniform4f(pu.uFov, tL, tR, tD, tU);
    g.Uniform4f(pu.uParams, roiHalfTan, sd.sharpness, gazeTanX, gazeTanY);
    g.Uniform3f(pu.uRow0, R_eye_to_head[0], R_eye_to_head[1], R_eye_to_head[2]);
    g.Uniform3f(pu.uRow1, R_eye_to_head[3], R_eye_to_head[4], R_eye_to_head[5]);
    g.Uniform3f(pu.uRow2, R_eye_to_head[6], R_eye_to_head[7], R_eye_to_head[8]);

    g.DrawArrays(kGlTriangles, 0, 3);
    unpackMsAcc += (nowMs() - t0);
}

struct VkDirectStereoBatch {
    SessionData& sd;
    uint32_t ringSlot = 0;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    bool active = false;
    double tStartMs = 0.0;

    explicit VkDirectStereoBatch(SessionData& s, uint32_t slot) : sd(s), ringSlot(slot) {}

    VkCommandBuffer begin() {
        if (active) return cb;
        tStartMs = nowMs();
        cb = sd.unpackCmdBufs[ringSlot][0];
        fence = sd.unpackFences[ringSlot][0];
        vkWaitForFences(sd.vkDevice, 1, &fence, VK_TRUE, UINT64_MAX);
        if (sd.gpuTimerPool != VK_NULL_HANDLE && sd.gpuTimerValid[ringSlot]) {
            uint64_t ts[2] = {};
            if (vkGetQueryPoolResults(sd.vkDevice, sd.gpuTimerPool, ringSlot * 2u, 2u,
                                      sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS &&
                ts[1] >= ts[0]) {
                sd.lastGpuUpscaleMs = static_cast<double>(ts[1] - ts[0]) * static_cast<double>(sd.gpuTimestampPeriodNs) * 1e-6;
            }
            sd.gpuTimerValid[ringSlot] = false;
        }
        vkResetFences(sd.vkDevice, 1, &fence);
        vkResetCommandBuffer(cb, 0);
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        vkBeginCommandBuffer(cb, &bi);
        if (sd.gpuTimerPool != VK_NULL_HANDLE) {
            vkCmdResetQueryPool(cb, sd.gpuTimerPool, ringSlot * 2u, 2u);
            vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, sd.gpuTimerPool, ringSlot * 2u);
        }
        active = true;
        return cb;
    }

    double finishAndSubmit() {
        if (!active) return 0.0;
        active = false;
        if (sd.gpuTimerPool != VK_NULL_HANDLE) {
            vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, sd.gpuTimerPool, ringSlot * 2u + 1u);
            sd.gpuTimerValid[ringSlot] = true;
        }
        vkEndCommandBuffer(cb);
        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cb, 0, nullptr};
        vkQueueSubmit(sd.vkQueue, 1, &si, fence);
        return nowMs() - tStartMs;
    }
};

static void recordOneEyeVulkanDirect(
    VkCommandBuffer cb, SessionData& sd, SwapchainData& sc, uint32_t arrayLayer,
    int32_t effDispMode, const XrRect2Di& srcRect, const XrRect2Di& dstRect, bool preserveExistingComp,
    float gazeTanX, float gazeTanY, bool eyeTrackActive,
    const XrFovf& fov, const float R_eye_to_head[9]
) {
    if (arrayLayer >= sc.arraySize) arrayLayer = 0;
    uint32_t lowIdx = sc.lastReleasedIdx;
    uint32_t compIdx = sc.activeCompIdx;

    VkImageMemoryBarrier lowToRead = {};
    lowToRead.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    lowToRead.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    lowToRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    lowToRead.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    lowToRead.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    lowToRead.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    lowToRead.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    lowToRead.image = sc.lowImages[lowIdx];
    lowToRead.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, arrayLayer, 1};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &lowToRead);

    VkRenderPass activeRp = (preserveExistingComp && sc.gfxLoadRenderPass != VK_NULL_HANDLE)
                                ? sc.gfxLoadRenderPass
                                : sc.gfxRenderPass;
    VkPipeline uberPipe = (preserveExistingComp && sc.gfxLoadPipeline != VK_NULL_HANDLE)
                              ? sc.gfxLoadPipeline
                              : sc.gfxPipeline;

    VkRenderPassBeginInfo rpBi = {};
    rpBi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpBi.renderPass = activeRp;
    rpBi.framebuffer = sc.compFbos[compIdx][arrayLayer];
    rpBi.renderArea = {
        {dstRect.offset.x, dstRect.offset.y},
        {static_cast<uint32_t>(dstRect.extent.width), static_cast<uint32_t>(dstRect.extent.height)}
    };
    vkCmdBeginRenderPass(cb, &rpBi, VK_SUBPASS_CONTENTS_INLINE);

    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, sd.plGfx, 0, 1, &sc.dsGfx[lowIdx][arrayLayer], 0, nullptr);

    VkViewport vp = {
        static_cast<float>(dstRect.offset.x),
        static_cast<float>(dstRect.offset.y),
        static_cast<float>(dstRect.extent.width),
        static_cast<float>(dstRect.extent.height),
        0.0f, 1.0f
    };
    vkCmdSetViewport(cb, 0, 1, &vp);

    float tL = tanRad(fov.angleLeft);
    float tR = tanRad(fov.angleRight);
    float tD = tanRad(fov.angleDown);
    float tU = tanRad(fov.angleUp);
    if (tR - tL < 1e-3f) { tL = -1.0f; tR = 1.0f; }
    if (tU - tD < 1e-3f) { tD = -1.0f; tU = 1.0f; }

    int32_t eyeInW = (srcRect.extent.width > 0) ? srcRect.extent.width : static_cast<int32_t>(sc.lowW);
    int32_t eyeInH = (srcRect.extent.height > 0) ? srcRect.extent.height : static_cast<int32_t>(sc.lowH);
    bool hasSubrect = (srcRect.offset.x != 0 || srcRect.offset.y != 0 ||
                       eyeInW != static_cast<int32_t>(sc.lowW) || eyeInH != static_cast<int32_t>(sc.lowH) ||
                       dstRect.offset.x != 0 || dstRect.offset.y != 0);

    int32_t dstOffX = (dstRect.offset.x > 0) ? dstRect.offset.x : 0;
    int32_t dstOffY = (dstRect.offset.y > 0) ? dstRect.offset.y : 0;
    int32_t dstOffPacked = (dstOffX & 0xFFFF) | ((dstOffY & 0xFFFF) << 16);

    int32_t roiLowW = minI32(sd.foveatedRoiLowPx, eyeInW);
    roiLowW = (roiLowW / 4) * 4;
    float roiHalfTan = 0.42f * (static_cast<float>(roiLowW) / static_cast<float>(eyeInW > 0 ? eyeInW : 1)) * (tR - tL)
                       + ((sd.eyeTrackMode == 1) ? sd.gazeProtectTanBonus : 0.0f);

    // sc.dsGfx binds sc.gfxLowViews (appFormat): when appFormat is SRGB, hardware texture unit decodes
    // sRGB->linear on sample and hardware ROP encodes linear->sRGB on write, so pass kSfGfxFlagSrgbInSrgbOut (2048)!
    int32_t flags = (effDispMode & 15) |
                    (sd.hudOn ? kSfGfxFlagHud : 0) |
                    ((sd.compareMode & 3) << kSfGfxFlagCompareShift) |
                    (sc.isSrgb ? kSfGfxFlagSrgbInSrgbOut : 0) |
                    (hasSubrect ? kSfGfxFlagSubrect : 0) |
                    (sd.fxaaOn ? kSfGfxFlagFxaa : 0) |
                    (eyeTrackActive ? kSfGfxFlagEyeTracked : 0);
    const float tanY0 = sd.lastSubmitBottomUp ? tD : tU;
    const float tanY1 = sd.lastSubmitBottomUp ? tU : tD;
    PushUpscaleGfx pc = {
        static_cast<int32_t>(sc.lowW), static_cast<int32_t>(sc.lowH),
        dstRect.extent.width, dstRect.extent.height,
        hasSubrect ? srcRect.offset.x : 0,
        hasSubrect ? srcRect.offset.y : 0,
        hasSubrect ? eyeInW           : dstRect.extent.width,
        hasSubrect ? eyeInH           : dstRect.extent.height,
        gazeTanX, gazeTanY, dstOffPacked, flags,
        tL, tR, tanY0, tanY1,
        R_eye_to_head[0], R_eye_to_head[1], R_eye_to_head[2],
        R_eye_to_head[3], R_eye_to_head[4], R_eye_to_head[5],
        R_eye_to_head[6], R_eye_to_head[7], R_eye_to_head[8],
        roiHalfTan, sd.sharpness
    };
    vkCmdPushConstants(cb, sd.plGfx, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);

    VkPipeline foveaPipe = (effDispMode == DISP_CRISP) ? sc.pipeFoveaCrisp
                         : (effDispMode == DISP_SGSR1) ? sc.pipeFoveaSgsr1
                         : (effDispMode == DISP_FGPU)  ? sc.pipeFoveaCatmull
                                                       : VK_NULL_HANDLE;

    if (!preserveExistingComp && !sd.hudOn && sc.pipePeriphBilinear != VK_NULL_HANDLE && foveaPipe != VK_NULL_HANDLE) {
        // Zero-overdraw specialized 5-scissor GMEM split:
        //  1) 4-GPR peripheral bilinear shader on up to 4 disjoint outer strips (0 matrix math, max wave occupancy)
        //  2) Specialized foveal shader (Crisp / SGSR1 / Catmull) strictly inside 32x32-aligned scFovea!
        SfScissorRect2D fovSc = sfComputeFovealScissorRect(
            dstRect.offset.x, dstRect.offset.y, dstRect.extent.width, dstRect.extent.height,
            gazeTanX, gazeTanY, roiHalfTan, tL, tR, tanY0, tanY1, R_eye_to_head);

        const int32_t dX0 = dstRect.offset.x;
        const int32_t dY0 = dstRect.offset.y;
        const int32_t dX1 = dX0 + dstRect.extent.width;
        const int32_t dY1 = dY0 + dstRect.extent.height;
        const int32_t fX0 = fovSc.x;
        const int32_t fY0 = fovSc.y;
        const int32_t fX1 = fovSc.x + fovSc.w;
        const int32_t fY1 = fovSc.y + fovSc.h;

        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, sc.pipePeriphBilinear);
        if (fovSc.w <= 0 || fovSc.h <= 0) {
            VkRect2D fullSc = rpBi.renderArea;
            vkCmdSetScissor(cb, 0, 1, &fullSc);
            vkCmdDraw(cb, 3, 1, 0, 0);
        } else {
            if (fY0 > dY0) {
                VkRect2D topSc = {{dX0, dY0}, {static_cast<uint32_t>(dX1 - dX0), static_cast<uint32_t>(fY0 - dY0)}};
                vkCmdSetScissor(cb, 0, 1, &topSc);
                vkCmdDraw(cb, 3, 1, 0, 0);
            }
            if (fY1 < dY1) {
                VkRect2D botSc = {{dX0, fY1}, {static_cast<uint32_t>(dX1 - dX0), static_cast<uint32_t>(dY1 - fY1)}};
                vkCmdSetScissor(cb, 0, 1, &botSc);
                vkCmdDraw(cb, 3, 1, 0, 0);
            }
            if (fX0 > dX0 && fY1 > fY0) {
                VkRect2D leftSc = {{dX0, fY0}, {static_cast<uint32_t>(fX0 - dX0), static_cast<uint32_t>(fY1 - fY0)}};
                vkCmdSetScissor(cb, 0, 1, &leftSc);
                vkCmdDraw(cb, 3, 1, 0, 0);
            }
            if (fX1 < dX1 && fY1 > fY0) {
                VkRect2D rightSc = {{fX1, fY0}, {static_cast<uint32_t>(dX1 - fX1), static_cast<uint32_t>(fY1 - fY0)}};
                vkCmdSetScissor(cb, 0, 1, &rightSc);
                vkCmdDraw(cb, 3, 1, 0, 0);
            }
            vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, foveaPipe);
            VkRect2D vkFovSc = {{fovSc.x, fovSc.y}, {static_cast<uint32_t>(fovSc.w), static_cast<uint32_t>(fovSc.h)}};
            vkCmdSetScissor(cb, 0, 1, &vkFovSc);
            vkCmdDraw(cb, 3, 1, 0, 0);
        }
    } else if (!preserveExistingComp && !sd.hudOn && effDispMode == DISP_BILINEAR && sc.pipePeriphBilinear != VK_NULL_HANDLE) {
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, sc.pipePeriphBilinear);
        VkRect2D scis = rpBi.renderArea;
        vkCmdSetScissor(cb, 0, 1, &scis);
        vkCmdDraw(cb, 3, 1, 0, 0);
    } else {
        vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, uberPipe);
        VkRect2D scis = rpBi.renderArea;
        vkCmdSetScissor(cb, 0, 1, &scis);
        vkCmdDraw(cb, 3, 1, 0, 0);
    }
    vkCmdEndRenderPass(cb);

    VkImageMemoryBarrier lowToAtt = {};
    lowToAtt.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    lowToAtt.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    lowToAtt.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    lowToAtt.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    lowToAtt.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    lowToAtt.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    lowToAtt.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    lowToAtt.image = sc.lowImages[lowIdx];
    lowToAtt.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, arrayLayer, 1};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &lowToAtt);
}

// Lazily allocates CDSP compute staging images (~70-89 MiB) ONLY when a session actually enters
// the NPU/compute path, keeping 100% of direct Vulkan/GLES titles zero-overhead in VRAM!
static bool ensureSwapchainComputeStaging(SessionData& sd, SwapchainData& sc) {
    if (sc.computeStagingReady) return true;
    if (!sc.supportsComputePack || sd.vkDevice == VK_NULL_HANDLE) return false;

    GlesContextScope glScope(sd);
    VkExternalMemoryImageCreateInfo extImgInfo = {
        VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, nullptr,
        VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT
    };

    for (uint32_t layer = 0; layer < sc.arraySize; layer++) {
        VkImageCreateInfo stgCi = {};
        stgCi.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        stgCi.pNext = sd.isGles ? &extImgInfo : nullptr;
        stgCi.imageType = VK_IMAGE_TYPE_2D;
        stgCi.format = VK_FORMAT_R8G8B8A8_UNORM;
        stgCi.extent = {sc.outW, sc.outH, 1};
        stgCi.mipLevels = 1;
        stgCi.arrayLayers = 1;
        stgCi.samples = VK_SAMPLE_COUNT_1_BIT;
        stgCi.tiling = VK_IMAGE_TILING_OPTIMAL;
        stgCi.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        stgCi.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(sd.vkDevice, &stgCi, nullptr, &sc.stagingOutImg[layer]) != VK_SUCCESS) return false;

        VkMemoryRequirements stgReq = {};
        vkGetImageMemoryRequirements(sd.vkDevice, sc.stagingOutImg[layer], &stgReq);
        uint32_t stgMt = findMemoryType(sd.vkPhys, stgReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VkMemoryDedicatedAllocateInfo stgDed = {
            VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, nullptr, sc.stagingOutImg[layer], VK_NULL_HANDLE
        };
        VkExportMemoryAllocateInfo stgExp = {
            VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, &stgDed,
            VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT
        };
        VkMemoryAllocateInfo stgMai = {
            VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, sd.isGles ? static_cast<const void*>(&stgExp) : nullptr,
            stgReq.size, stgMt
        };
        if (vkAllocateMemory(sd.vkDevice, &stgMai, nullptr, &sc.stagingOutMem[layer]) != VK_SUCCESS) return false;
        vkBindImageMemory(sd.vkDevice, sc.stagingOutImg[layer], sc.stagingOutMem[layer], 0);

        if (sd.isGles && glScope.valid) {
            importVkMemToGlesTexture(sd, sc.stagingOutMem[layer], stgReq.size, kGlRgba8,
                                     sc.outW, sc.outH, 1, sc.stagingOutGlTex[layer], sc.stagingOutGlMem[layer]);
        }

        VkImageViewCreateInfo stgViewCi = {};
        stgViewCi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        stgViewCi.image = sc.stagingOutImg[layer];
        stgViewCi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        stgViewCi.format = VK_FORMAT_R8G8B8A8_UNORM;
        stgViewCi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(sd.vkDevice, &stgViewCi, nullptr, &sc.stagingOutView[layer]) != VK_SUCCESS) return false;
    }

    // On GLES, real appSwapchain images are GL textures, so allocate OPAQUE_FD bridge VkImages if compute is requested.
    if (sd.isGles) {
        sc.ownsLowVkImages = true;
        VkFormat viewFormats[2] = {sc.appFormat, sc.sampleUnormFormat};
        VkImageFormatListCreateInfo fmtList = {
            VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, &extImgInfo, 2, viewFormats
        };
        for (uint32_t i = 0; i < sc.imgCount; i++) {
            VkImageCreateInfo liCi = {};
            liCi.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
            liCi.pNext = sc.isSrgb ? static_cast<const void*>(&fmtList) : static_cast<const void*>(&extImgInfo);
            liCi.flags = sc.isSrgb ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0;
            liCi.imageType = VK_IMAGE_TYPE_2D;
            liCi.format = sc.appFormat;
            liCi.extent = {sc.lowW, sc.lowH, 1};
            liCi.mipLevels = 1;
            liCi.arrayLayers = sc.arraySize;
            liCi.samples = VK_SAMPLE_COUNT_1_BIT;
            liCi.tiling = VK_IMAGE_TILING_OPTIMAL;
            liCi.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                         VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            liCi.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            if (vkCreateImage(sd.vkDevice, &liCi, nullptr, &sc.lowImages[i]) != VK_SUCCESS) return false;

            VkMemoryRequirements mreq = {};
            vkGetImageMemoryRequirements(sd.vkDevice, sc.lowImages[i], &mreq);
            uint32_t mt = findMemoryType(sd.vkPhys, mreq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            VkMemoryDedicatedAllocateInfo lowDed = {
                VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, nullptr, sc.lowImages[i], VK_NULL_HANDLE
            };
            VkExportMemoryAllocateInfo lowExp = {
                VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, &lowDed,
                VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT
            };
            VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &lowExp, mreq.size, mt};
            if (vkAllocateMemory(sd.vkDevice, &mai, nullptr, &sc.lowMems[i]) != VK_SUCCESS) return false;
            vkBindImageMemory(sd.vkDevice, sc.lowImages[i], sc.lowMems[i], 0);
            if (glScope.valid) {
                importVkMemToGlesTexture(sd, sc.lowMems[i], mreq.size, sc.glInternalFormat,
                                         sc.lowW, sc.lowH, sc.arraySize, sc.bridgeLowGlTex[i], sc.lowGlMem[i]);
            }
        }
    }

    for (uint32_t i = 0; i < sc.imgCount; i++) {
        for (uint32_t layer = 0; layer < sc.arraySize; layer++) {
            VkImageViewCreateInfo lvCi = {};
            lvCi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
            lvCi.image = sc.lowImages[i];
            lvCi.viewType = VK_IMAGE_VIEW_TYPE_2D;
            // On Vulkan real swapchain images without MUTABLE_FORMAT_BIT, use appFormat if UNORM view is disallowed
            lvCi.format = (!sd.isGles && sc.isSrgb) ? sc.appFormat : sc.sampleUnormFormat;
            lvCi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1};
            if (vkCreateImageView(sd.vkDevice, &lvCi, nullptr, &sc.lowViews[i][layer]) != VK_SUCCESS) return false;

            VkDescriptorSetAllocateInfo dsAiP = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, sd.descPool, 1, &sd.dslPack};
            vkAllocateDescriptorSets(sd.vkDevice, &dsAiP, &sc.dsPack[i][layer]);
            VkDescriptorImageInfo diLow = {sd.linearSampler, sc.lowViews[i][layer], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkDescriptorBufferInfo dbIn = {sd.bufIn, 0, VK_WHOLE_SIZE};
            VkWriteDescriptorSet wP[2] = {
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sc.dsPack[i][layer], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diLow, nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sc.dsPack[i][layer], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dbIn, nullptr},
            };
            vkUpdateDescriptorSets(sd.vkDevice, 2, wP, 0, nullptr);

            VkDescriptorSetAllocateInfo dsAiU = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, sd.descPool, 1, &sd.dslUnpack};
            vkAllocateDescriptorSets(sd.vkDevice, &dsAiU, &sc.dsUnpack[i][layer]);
            VkDescriptorBufferInfo dbOut = {sd.bufOut, 0, VK_WHOLE_SIZE};
            VkDescriptorImageInfo diStg = {VK_NULL_HANDLE, sc.stagingOutView[layer], VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet wU[3] = {
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sc.dsUnpack[i][layer], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diLow, nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sc.dsUnpack[i][layer], 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &dbOut, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sc.dsUnpack[i][layer], 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &diStg, nullptr, nullptr},
            };
            vkUpdateDescriptorSets(sd.vkDevice, 3, wU, 0, nullptr);
        }
    }

    vkResetCommandBuffer(sd.cmdBuf, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    vkBeginCommandBuffer(sd.cmdBuf, &bi);
    VkImageMemoryBarrier initBarriers[kMaxScImages + kMaxArrayLayers] = {};
    uint32_t nb = 0;
    for (uint32_t layer = 0; layer < sc.arraySize; layer++) {
        initBarriers[nb].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        initBarriers[nb].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        initBarriers[nb].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        initBarriers[nb].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        initBarriers[nb].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        initBarriers[nb].image = sc.stagingOutImg[layer];
        initBarriers[nb].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        nb++;
    }
    if (sd.isGles) {
        for (uint32_t i = 0; i < sc.imgCount; i++) {
            initBarriers[nb].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            initBarriers[nb].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            initBarriers[nb].newLayout = VK_IMAGE_LAYOUT_GENERAL;
            initBarriers[nb].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            initBarriers[nb].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            initBarriers[nb].image = sc.lowImages[i];
            initBarriers[nb].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, sc.arraySize};
            nb++;
        }
    }
    vkCmdPipelineBarrier(sd.cmdBuf, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 0, nullptr, 0, nullptr, nb, initBarriers);
    vkEndCommandBuffer(sd.cmdBuf);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &sd.cmdBuf, 0, nullptr};
    vkQueueSubmit(sd.vkQueue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(sd.vkQueue);
    sc.computeStagingReady = true;
    return true;
}

static void upscaleOneEyeView(
    SessionData& sd, SwapchainData& sc, uint32_t arrayLayer, uint32_t ringSlot, bool asyncSem,
    float gazeTanX, float gazeTanY,
    const XrFovf& fov, const float R_eye_to_head[9],
    double& packMsAcc, double& cdspMsAcc, double& unpackMsAcc, bool& usedNpu
) {
    if (!ensureSwapchainComputeStaging(sd, sc)) return;
    if (arrayLayer >= sc.arraySize) arrayLayer = 0;
    uint32_t lowIdx = sc.lastReleasedIdx;
    uint32_t compIdx = sc.activeCompIdx;

    if (sd.isGles && sc.lowGlTex[lowIdx] && sc.bridgeLowGlTex[lowIdx] && sd.gl.CopyImageSubData) {
        uint32_t target = (sc.arraySize > 1) ? kGlTexture2DArray : kGlTexture2D;
        sd.gl.CopyImageSubData(
            sc.lowGlTex[lowIdx], target, 0, 0, 0, static_cast<int32_t>(arrayLayer),
            sc.bridgeLowGlTex[lowIdx], target, 0, 0, 0, static_cast<int32_t>(arrayLayer),
            static_cast<int32_t>(sc.lowW), static_cast<int32_t>(sc.lowH), 1);
    }

    VkImage lowImg = sc.lowImages[lowIdx];
    VkImage compImg = sc.compImages[compIdx];
    VkDescriptorSet dsPack = sc.dsPack[lowIdx][arrayLayer];
    VkDescriptorSet dsUnpack = sc.dsUnpack[lowIdx][arrayLayer];

    int32_t compDispMode = (sd.dispMode == DISP_CRISP)       ? DISP_SGSR1
                         : (sd.dispMode == DISP_CRISP_SPLIT) ? DISP_SGSR1_SPLIT
                                                             : sd.dispMode;
    int32_t baseFlags = (compDispMode & 15) |
                        (sd.hudOn ? kSfCompFlagHud : 0) |
                        (sc.swapRB ? kSfCompFlagSwapRB : 0) |
                        ((sd.compareMode & 3) << kSfCompFlagCompareShift);
    bool wantNpu = sd.npuReady && (sd.dispMode == DISP_NPU || sd.dispMode == DISP_SPLIT);
    bool useSem = asyncSem && !sd.fullEyeMode;

    if (useSem && sc.bridgeLowGlTex[lowIdx]) {
        uint32_t lowTex = sc.bridgeLowGlTex[lowIdx];
        uint32_t layoutGen = kGlLayoutGeneralExt;
        sd.gl.SignalSemaphoreEXT(sd.glSemAppDone[ringSlot][arrayLayer], 0, nullptr, 1, &lowTex, &layoutGen);
        sd.gl.Flush();
    }

    float tL = tanRad(fov.angleLeft);
    float tR = tanRad(fov.angleRight);
    float tD = tanRad(fov.angleDown);
    float tU = tanRad(fov.angleUp);
    if (tR - tL < 1e-3f) { tL = -1.0f; tR = 1.0f; }
    if (tU - tD < 1e-3f) { tD = -1.0f; tU = 1.0f; }
    float tanY0 = sd.isGles ? tD : tU;
    float tanY1 = sd.isGles ? tU : tD;

    // Project eye-tracked head gaze (gazeTanX, gazeTanY, -1) into this eye's UV: d_eye = R^T * (gx, gy, -1)
    float ex = R_eye_to_head[0] * gazeTanX + R_eye_to_head[3] * gazeTanY - R_eye_to_head[6];
    float ey = R_eye_to_head[1] * gazeTanX + R_eye_to_head[4] * gazeTanY - R_eye_to_head[7];
    float ez = R_eye_to_head[2] * gazeTanX + R_eye_to_head[5] * gazeTanY - R_eye_to_head[8];
    float invEz = (-ez > 1e-3f) ? (1.0f / (-ez)) : 1.0f;
    float u0 = ((ex * invEz) - tL) / (tR - tL);
    float v0 = ((ey * invEz) - tanY0) / (tanY1 - tanY0);
    if (u0 < 0.08f) u0 = 0.08f;
    if (u0 > 0.92f) u0 = 0.92f;
    if (v0 < 0.08f) v0 = 0.08f;
    if (v0 > 0.92f) v0 = 0.92f;

    if (!sd.fullEyeMode) {
        int32_t roiLowW = minI32(sd.foveatedRoiLowPx, static_cast<int32_t>(sc.lowW));
        int32_t roiLowH = minI32(sd.foveatedRoiLowPx, static_cast<int32_t>(sc.lowH));
        if (wantNpu) {
            roiLowW = minI32(roiLowW, 1024);
            roiLowH = minI32(roiLowH, 1024);
        }
        roiLowW = (roiLowW / 4) * 4;
        roiLowH = (roiLowH / 4) * 4;

        int32_t cxLow = static_cast<int32_t>(u0 * static_cast<float>(sc.lowW) + 0.5f);
        int32_t cyLow = static_cast<int32_t>(v0 * static_cast<float>(sc.lowH) + 0.5f);
        int32_t roiLowX = ((cxLow - roiLowW / 2) / 4) * 4;
        int32_t roiLowY = ((cyLow - roiLowH / 2) / 4) * 4;
        if (roiLowX < 0) roiLowX = 0;
        if (roiLowY < 0) roiLowY = 0;
        if (roiLowX + roiLowW > static_cast<int32_t>(sc.lowW)) roiLowX = ((static_cast<int32_t>(sc.lowW) - roiLowW) / 4) * 4;
        if (roiLowY + roiLowH > static_cast<int32_t>(sc.lowH)) roiLowY = ((static_cast<int32_t>(sc.lowH) - roiLowH) / 4) * 4;

        int32_t mw = roiLowW / 4;
        int32_t mh = roiLowH / 4;
        int32_t bpr = (mw + 31) / 32;

        bool okNpu = false;
        VkSemaphore appSem = useSem ? sd.vkSemAppDone[ringSlot][arrayLayer] : VK_NULL_HANDLE;
        if (wantNpu) {
            double t0 = nowMs();
            PushPack pPack = {roiLowX, roiLowY, mw, mh, bpr, static_cast<int32_t>(sc.lowW), static_cast<int32_t>(sc.lowH)};
            recordAndSubmitPack(sd, lowImg, arrayLayer, dsPack, pPack, true, appSem);
            double t1 = nowMs();
            packMsAcc += (t1 - t0);

            okNpu = runDaemonStrip(sd, static_cast<uint32_t>(mw), static_cast<uint32_t>(mh), 0, static_cast<uint32_t>(mh));
            cdspMsAcc += (nowMs() - t1);
        }

        double t2 = nowMs();
        int32_t feather = (roiLowW < static_cast<int32_t>(sc.lowW)) ? 32 : 0;
        float roiHalfTan = 0.42f * (static_cast<float>(roiLowW) / static_cast<float>(sc.lowW)) * (tR - tL)
                           + ((sd.eyeTrackMode == 1) ? sd.gazeProtectTanBonus : 0.0f);
        PushUnpack pUnpack = {
            static_cast<int32_t>(sc.lowW), static_cast<int32_t>(sc.lowH),
            static_cast<int32_t>(sc.outW), static_cast<int32_t>(sc.outH),
            roiLowX * 2, roiLowY * 2, roiLowW * 2, roiLowH * 2,
            bpr, okNpu ? 1 : 0, feather, baseFlags,
            tL, tR, tanY0, tanY1,
            R_eye_to_head[0], R_eye_to_head[1], R_eye_to_head[2],
            R_eye_to_head[3], R_eye_to_head[4], R_eye_to_head[5],
            R_eye_to_head[6], R_eye_to_head[7], R_eye_to_head[8],
            roiHalfTan, sd.sharpness
        };
        recordAndSubmitUnpackAndCopy(sd, sc, lowImg, compImg, arrayLayer, dsUnpack, pUnpack,
                                     !wantNpu, true, useSem, ringSlot, wantNpu ? VK_NULL_HANDLE : appSem);
        unpackMsAcc += (nowMs() - t2);
        usedNpu = okNpu;
    } else {
        int32_t mw = static_cast<int32_t>(sc.lowW) / 4;
        int32_t mhTotal = static_cast<int32_t>(sc.lowH) / 4;
        int32_t mhTop = mhTotal / 2;
        int32_t mhBot = mhTotal - mhTop;
        int32_t bpr = (mw + 31) / 32;
        int32_t halo = minI32(4, mhBot);

        struct StripSpec { int32_t roiY; int32_t mhIn; int32_t yKeep0; int32_t mhOut; int32_t outY; };
        StripSpec strips[2] = {
            {0,                  mhTop + halo, 0,    mhTop, 0},
            {(mhTop - halo) * 4, mhBot + halo, halo, mhBot, mhTop * 8},
        };

        bool allOk = wantNpu;
        bool transitionedLow = false;
        for (int s = 0; s < 2 && allOk; s++) {
            double t0 = nowMs();
            PushPack pPack = {0, strips[s].roiY, mw, strips[s].mhIn, bpr,
                              static_cast<int32_t>(sc.lowW), static_cast<int32_t>(sc.lowH)};
            recordAndSubmitPack(sd, lowImg, arrayLayer, dsPack, pPack, s == 0, VK_NULL_HANDLE);
            transitionedLow = true;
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
                bpr, 1, 0, baseFlags | 64,
                tL, tR, tanY0, tanY1,
                R_eye_to_head[0], R_eye_to_head[1], R_eye_to_head[2],
                R_eye_to_head[3], R_eye_to_head[4], R_eye_to_head[5],
                R_eye_to_head[6], R_eye_to_head[7], R_eye_to_head[8],
                0.0f, 0.0f
            };
            recordAndSubmitUnpackAndCopy(sd, sc, lowImg, compImg, arrayLayer, dsUnpack, pUnpack,
                                         false, s == 1, false, 0, VK_NULL_HANDLE);
            unpackMsAcc += (nowMs() - t2);
        }

        if (!allOk) {
            double t2 = nowMs();
            PushUnpack fb = {
                static_cast<int32_t>(sc.lowW), static_cast<int32_t>(sc.lowH),
                static_cast<int32_t>(sc.outW), static_cast<int32_t>(sc.outH),
                0, 0, static_cast<int32_t>(sc.outW), static_cast<int32_t>(sc.outH),
                bpr, 0, 0, baseFlags,
                tL, tR, tanY0, tanY1,
                R_eye_to_head[0], R_eye_to_head[1], R_eye_to_head[2],
                R_eye_to_head[3], R_eye_to_head[4], R_eye_to_head[5],
                R_eye_to_head[6], R_eye_to_head[7], R_eye_to_head[8],
                0.0f, 0.0f
            };
            recordAndSubmitUnpackAndCopy(sd, sc, lowImg, compImg, arrayLayer, dsUnpack, fb,
                                         !transitionedLow, true, false, 0, VK_NULL_HANDLE);
            unpackMsAcc += (nowMs() - t2);
        }
        usedNpu = allOk;
    }
}

static XrResult appendExtensionString(
    uint32_t baseLen, char* tmpBuf, uint32_t tmpCap,
    const char* const* reqExts, uint32_t reqCount,
    uint32_t bufferCapacityInput, uint32_t* bufferCountOutput, char* buffer
) {
    size_t curLen = (baseLen > 0 && tmpBuf[0]) ? strlen(tmpBuf) : 0;
    for (uint32_t i = 0; i < reqCount; i++) {
        if (!strstr(tmpBuf, reqExts[i])) {
            size_t addLen = strlen(reqExts[i]);
            if (curLen + 1 + addLen + 1 < tmpCap) {
                if (curLen > 0) tmpBuf[curLen++] = ' ';
                memcpy(tmpBuf + curLen, reqExts[i], addLen);
                curLen += addLen;
                tmpBuf[curLen] = '\0';
            }
        }
    }
    uint32_t total = static_cast<uint32_t>(curLen + 1);
    *bufferCountOutput = total;
    if (bufferCapacityInput == 0) return XR_SUCCESS;
    if (bufferCapacityInput < total) return XR_ERROR_SIZE_INSUFFICIENT;
    memcpy(buffer, tmpBuf, total);
    return XR_SUCCESS;
}

// --- Intercepted OpenXR Entry Points ---

static XrResult XRAPI_CALL layer_xrEnumerateViewConfigurationViews(
    XrInstance instance, XrSystemId systemId, XrViewConfigurationType viewConfigurationType,
    uint32_t viewCapacityInput, uint32_t* viewCountOutput, XrViewConfigurationView* views
) {
    PFN_xrEnumerateViewConfigurationViews nextFn = nullptr;
    float cachedScale = 5.0f / 7.0f;
    uint32_t cachedPx = 0u;
    bool wasCached = false;
    uint32_t prevOrigW = 0u, prevOrigH = 0u;
    {
        SpinGuard lk;
        InstanceData* id = findInstance(instance);
        if (!id || !id->nextEnumViews) return XR_ERROR_HANDLE_INVALID;
        nextFn = id->nextEnumViews;
        wasCached = id->targetCached;
        cachedScale = id->renderScale;
        cachedPx = id->renderPx;
        prevOrigW = id->origRecW;
        prevOrigH = id->origRecH;
    }
    XrResult res = nextFn(instance, systemId, viewConfigurationType, viewCapacityInput, viewCountOutput, views);
    if (res == XR_SUCCESS && views != nullptr && viewCapacityInput > 0 &&
        viewConfigurationType == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) {
        float scale = cachedScale;
        uint32_t renderPx = cachedPx;
        if (!wasCached) {
            readConfiguredRenderTarget(scale, renderPx);
        }
        uint32_t n = *viewCountOutput;
        uint32_t origW0 = views[0].recommendedImageRectWidth;
        uint32_t origH0 = views[0].recommendedImageRectHeight;
        float effScale = scale;
        if (renderPx > 0u && origW0 > 0u) {
            uint32_t clampedW0 = (renderPx < origW0) ? renderPx : origW0;
            effScale = static_cast<float>(clampedW0) / static_cast<float>(origW0);
        }
        for (uint32_t i = 0; i < n; i++) {
            uint32_t ow = views[i].recommendedImageRectWidth;
            uint32_t oh = views[i].recommendedImageRectHeight;
            if (renderPx > 0u && ow > 0u) {
                uint32_t cw = (renderPx < ow) ? renderPx : ow;
                views[i].recommendedImageRectWidth  = cw;
                views[i].recommendedImageRectHeight = (static_cast<uint32_t>(static_cast<float>(oh) * (static_cast<float>(cw) / static_cast<float>(ow)) + 0.5f) / 4u) * 4u;
            } else {
                views[i].recommendedImageRectWidth  = (static_cast<uint32_t>(static_cast<float>(ow) * effScale + 0.5f) / 4u) * 4u;
                views[i].recommendedImageRectHeight = (static_cast<uint32_t>(static_cast<float>(oh) * effScale + 0.5f) / 4u) * 4u;
            }
        }
        {
            SpinGuard lk;
            InstanceData* id = findInstance(instance);
            if (id) {
                id->targetCached = true;
                id->renderScale = effScale;
                id->renderPx = renderPx;
                id->origRecW = origW0;
                id->origRecH = origH0;
                id->scaledRecW = views[0].recommendedImageRectWidth;
                id->scaledRecH = views[0].recommendedImageRectHeight;
#ifndef SF_ANDROID_BIONIC
                publishOxrRecommendedExtentLocked(id->scaledRecW > 0u ? id->scaledRecW : id->origRecW,
                                                  id->scaledRecH > 0u ? id->scaledRecH : id->origRecH);
#endif
            }
        }
        // Log only once on initial enumeration or if runtime recommended dimensions change (UE4 polls this 2x/frame)
        if (prevOrigW != origW0 || prevOrigH != origH0) {
            SF_LOGI("EnumerateViews: scale=%.4f renderPx=%u recommended=%ux%u -> %ux%u",
                    effScale, renderPx, origW0, origH0, views[0].recommendedImageRectWidth, views[0].recommendedImageRectHeight);
        }
    }
    return res;
}

static XrResult XRAPI_CALL layer_xrGetVulkanInstanceExtensionsKHR(
    XrInstance instance, XrSystemId systemId, uint32_t bufferCapacityInput, uint32_t* bufferCountOutput, char* buffer
) {
    PFN_xrGetVulkanInstanceExtensionsKHR nextFn = nullptr;
    {
        SpinGuard lk;
        InstanceData* id = findInstance(instance);
        if (!id || !id->nextGetVkInstExts) return XR_ERROR_FUNCTION_UNSUPPORTED;
        nextFn = id->nextGetVkInstExts;
    }
    uint32_t baseLen = 0;
    XrResult r = nextFn(instance, systemId, 0, &baseLen, nullptr);
    if (r != XR_SUCCESS) return r;
    char tmp[4096] = {};
    if (baseLen > 0 && baseLen < sizeof(tmp)) {
        r = nextFn(instance, systemId, baseLen, &baseLen, tmp);
        if (r != XR_SUCCESS) return r;
    }
    const char* needed[] = {
        "VK_KHR_external_memory_capabilities",
        "VK_KHR_get_physical_device_properties2",
    };
    return appendExtensionString(baseLen, tmp, sizeof(tmp), needed, 2, bufferCapacityInput, bufferCountOutput, buffer);
}

static XrResult XRAPI_CALL layer_xrCreateVulkanInstanceKHR(
    XrInstance instance, const XrVulkanInstanceCreateInfoKHR* createInfo, VkInstance* vulkanInstance, VkResult* vulkanResult
) {
    PFN_xrCreateVulkanInstanceKHR nextFn = nullptr;
    {
        SpinGuard lk;
        InstanceData* id = findInstance(instance);
        if (!id || !id->nextCreateVkInst) return XR_ERROR_FUNCTION_UNSUPPORTED;
        nextFn = id->nextCreateVkInst;
    }
    const char* exts[64] = {};
    uint32_t count = 0;
    if (createInfo->vulkanCreateInfo) {
        for (uint32_t i = 0; i < createInfo->vulkanCreateInfo->enabledExtensionCount && count < 60; i++) {
            exts[count++] = createInfo->vulkanCreateInfo->ppEnabledExtensionNames[i];
        }
    }
    const char* needed[] = {
        "VK_KHR_external_memory_capabilities",
        "VK_KHR_get_physical_device_properties2",
    };
    for (uint32_t k = 0; k < 2; k++) {
        bool found = false;
        for (uint32_t i = 0; i < count; i++) {
            if (strcmp(exts[i], needed[k]) == 0) { found = true; break; }
        }
        if (!found) exts[count++] = needed[k];
    }
    VkInstanceCreateInfo modVk = *createInfo->vulkanCreateInfo;
    modVk.enabledExtensionCount = count;
    modVk.ppEnabledExtensionNames = exts;

    XrVulkanInstanceCreateInfoKHR modXr = *createInfo;
    modXr.vulkanCreateInfo = &modVk;
    return nextFn(instance, &modXr, vulkanInstance, vulkanResult);
}

static XrResult XRAPI_CALL layer_xrGetVulkanDeviceExtensionsKHR(
    XrInstance instance, XrSystemId systemId, uint32_t bufferCapacityInput, uint32_t* bufferCountOutput, char* buffer
) {
    PFN_xrGetVulkanDeviceExtensionsKHR nextFn = nullptr;
    {
        SpinGuard lk;
        InstanceData* id = findInstance(instance);
        if (!id || !id->nextGetVkDevExts) return XR_ERROR_FUNCTION_UNSUPPORTED;
        nextFn = id->nextGetVkDevExts;
    }
    uint32_t baseLen = 0;
    XrResult r = nextFn(instance, systemId, 0, &baseLen, nullptr);
    if (r != XR_SUCCESS) return r;
    char tmp[4096] = {};
    if (baseLen > 0 && baseLen < sizeof(tmp)) {
        r = nextFn(instance, systemId, baseLen, &baseLen, tmp);
        if (r != XR_SUCCESS) return r;
    }
    const char* needed[] = {
        "VK_KHR_external_memory",
        "VK_KHR_external_memory_fd",
        "VK_EXT_external_memory_dma_buf",
        "VK_KHR_image_format_list",
    };
    return appendExtensionString(baseLen, tmp, sizeof(tmp), needed, 4, bufferCapacityInput, bufferCountOutput, buffer);
}

static XrResult XRAPI_CALL layer_xrCreateVulkanDeviceKHR(
    XrInstance instance, const XrVulkanDeviceCreateInfoKHR* createInfo, VkDevice* vulkanDevice, VkResult* vulkanResult
) {
    PFN_xrCreateVulkanDeviceKHR nextFn = nullptr;
    {
        SpinGuard lk;
        InstanceData* id = findInstance(instance);
        if (!id || !id->nextCreateVkDev) return XR_ERROR_FUNCTION_UNSUPPORTED;
        nextFn = id->nextCreateVkDev;
    }
    const char* exts[128] = {};
    uint32_t count = 0;
    if (createInfo->vulkanCreateInfo) {
        for (uint32_t i = 0; i < createInfo->vulkanCreateInfo->enabledExtensionCount && count < 120; i++) {
            exts[count++] = createInfo->vulkanCreateInfo->ppEnabledExtensionNames[i];
        }
    }
    const char* needed[] = {
        "VK_KHR_external_memory",
        "VK_KHR_external_memory_fd",
        "VK_EXT_external_memory_dma_buf",
        "VK_KHR_image_format_list",
    };
    for (uint32_t k = 0; k < 4; k++) {
        bool found = false;
        for (uint32_t i = 0; i < count; i++) {
            if (strcmp(exts[i], needed[k]) == 0) { found = true; break; }
        }
        if (!found) exts[count++] = needed[k];
    }
    VkDeviceCreateInfo modVk = *createInfo->vulkanCreateInfo;
    modVk.enabledExtensionCount = count;
    modVk.ppEnabledExtensionNames = exts;

    XrVulkanDeviceCreateInfoKHR modXr = *createInfo;
    modXr.vulkanCreateInfo = &modVk;
    return nextFn(instance, &modXr, vulkanDevice, vulkanResult);
}

static XrResult XRAPI_CALL layer_xrCreateSession(
    XrInstance instance, const XrSessionCreateInfo* createInfo, XrSession* session
) {
    InstanceData id;
    {
        SpinGuard lk;
        InstanceData* ptr = findInstance(instance);
        if (!ptr) return XR_ERROR_HANDLE_INVALID;
        id = *ptr;
    }
    XrResult res = id.nextCreateSession(instance, createInfo, session);
    if (res != XR_SUCCESS) return res;

    const XrGraphicsBindingVulkanKHR* vkBind = nullptr;
    const XrGraphicsBindingOpenGLESAndroidKHR* glesBind = nullptr;
    for (const auto* p = reinterpret_cast<const XrBaseInStructure*>(createInfo->next); p != nullptr; p = p->next) {
        if (p->type == XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR) {
            vkBind = reinterpret_cast<const XrGraphicsBindingVulkanKHR*>(p);
            break;
        }
        if (p->type == XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR) {
            glesBind = reinterpret_cast<const XrGraphicsBindingOpenGLESAndroidKHR*>(p);
            break;
        }
    }

    SessionData sd = {};
    sd.used = true;
    sd.session = *session;
    sd.instance = instance;
    if (vkBind && vkBind->device != VK_NULL_HANDLE) {
        sd.isGles = false;
        sd.vkInstance = vkBind->instance;
        sd.vkPhys = vkBind->physicalDevice;
        sd.vkDevice = vkBind->device;
        sd.queueFamily = vkBind->queueFamilyIndex;
        vkGetDeviceQueue(sd.vkDevice, vkBind->queueFamilyIndex, vkBind->queueIndex, &sd.vkQueue);
        initVulkanPipelines(sd);
    } else if (glesBind && glesBind->display != nullptr && glesBind->context != nullptr) {
        sd.isGles = true;
        sd.eglDisplay = glesBind->display;
        sd.eglConfig = glesBind->config;
        sd.eglContext = glesBind->context;
        if (initGlesDispatchAndStandaloneVulkan(sd)) {
            initVulkanPipelines(sd);
        }
    }

    SpinGuard lk;
    for (uint32_t i = 0; i < kMaxSessions; i++) {
        if (!gSessions[i].used) {
            gSessions[i] = sd;
            break;
        }
    }
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL layer_xrDestroySession(XrSession session) {
    SessionData sd = {};
    InstanceData id = {};
    {
        SpinGuard lk;
        SessionData* sPtr = findSession(session);
        if (!sPtr) return XR_ERROR_HANDLE_INVALID;
        sd = *sPtr;
        *sPtr = SessionData{};
        InstanceData* iPtr = findInstance(sd.instance);
        if (iPtr) id = *iPtr;
    }
    if (sd.isGles && sd.gl.ready) {
        GlesContextScope glScope(sd);
        if (glScope.valid) {
            if (sd.hasExtSemaphores && sd.gl.DeleteSemaphoresEXT) {
                for (uint32_t s = 0; s < kFrameRing; s++) {
                    for (uint32_t l = 0; l < kMaxArrayLayers; l++) {
                        if (sd.glSemAppDone[s][l])    sd.gl.DeleteSemaphoresEXT(1, &sd.glSemAppDone[s][l]);
                        if (sd.glSemUnpackDone[s][l]) sd.gl.DeleteSemaphoresEXT(1, &sd.glSemUnpackDone[s][l]);
                    }
                }
            }
            if (sd.glDirectFbo && sd.gl.eglGetCurrentContext() == sd.glDirectCtx && sd.gl.DeleteFramebuffers) {
                sd.gl.DeleteFramebuffers(1, &sd.glDirectFbo);
            }
            if (sd.glDirectVao && sd.gl.eglGetCurrentContext() == sd.glDirectCtx && sd.gl.DeleteVertexArrays) {
                sd.gl.DeleteVertexArrays(1, &sd.glDirectVao);
            }
            if (sd.glLinearSampler && sd.gl.DeleteSamplers) sd.gl.DeleteSamplers(1, &sd.glLinearSampler);
            if (sd.glProg2D.prog && sd.gl.DeleteProgram)   sd.gl.DeleteProgram(sd.glProg2D.prog);
            if (sd.glProgArr.prog && sd.gl.DeleteProgram)  sd.gl.DeleteProgram(sd.glProgArr.prog);
        }
    }
    if (sd.isGles && sd.helperEglCtx && sd.gl.eglDestroyContext) {
        sd.gl.eglDestroyContext(sd.eglDisplay, sd.helperEglCtx);
    }
    if (sd.vkDevice != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(sd.vkDevice);
        for (uint32_t s = 0; s < kFrameRing; s++) {
            for (uint32_t l = 0; l < kMaxArrayLayers; l++) {
                if (sd.vkSemAppDone[s][l])    vkDestroySemaphore(sd.vkDevice, sd.vkSemAppDone[s][l], nullptr);
                if (sd.vkSemUnpackDone[s][l]) vkDestroySemaphore(sd.vkDevice, sd.vkSemUnpackDone[s][l], nullptr);
                if (sd.unpackFences[s][l])    vkDestroyFence(sd.vkDevice, sd.unpackFences[s][l], nullptr);
            }
        }
        if (sd.gpuTimerPool)  vkDestroyQueryPool(sd.vkDevice, sd.gpuTimerPool, nullptr);
        if (sd.packFence)     vkDestroyFence(sd.vkDevice, sd.packFence, nullptr);
        if (sd.cmdPool)       vkDestroyCommandPool(sd.vkDevice, sd.cmdPool, nullptr);
        if (sd.descPool)      vkDestroyDescriptorPool(sd.vkDevice, sd.descPool, nullptr);
        if (sd.pipePack)      vkDestroyPipeline(sd.vkDevice, sd.pipePack, nullptr);
        if (sd.pipeUnpack)    vkDestroyPipeline(sd.vkDevice, sd.pipeUnpack, nullptr);
        if (sd.plPack)        vkDestroyPipelineLayout(sd.vkDevice, sd.plPack, nullptr);
        if (sd.plUnpack)      vkDestroyPipelineLayout(sd.vkDevice, sd.plUnpack, nullptr);
        if (sd.plGfx)         vkDestroyPipelineLayout(sd.vkDevice, sd.plGfx, nullptr);
        if (sd.dslPack)       vkDestroyDescriptorSetLayout(sd.vkDevice, sd.dslPack, nullptr);
        if (sd.dslUnpack)     vkDestroyDescriptorSetLayout(sd.vkDevice, sd.dslUnpack, nullptr);
        if (sd.dslGfx)        vkDestroyDescriptorSetLayout(sd.vkDevice, sd.dslGfx, nullptr);
        if (sd.modPack)       vkDestroyShaderModule(sd.vkDevice, sd.modPack, nullptr);
        if (sd.modUnpack)     vkDestroyShaderModule(sd.vkDevice, sd.modUnpack, nullptr);
        if (sd.modGfxVert)    vkDestroyShaderModule(sd.vkDevice, sd.modGfxVert, nullptr);
        if (sd.modGfxFrag)    vkDestroyShaderModule(sd.vkDevice, sd.modGfxFrag, nullptr);
        if (sd.linearSampler) vkDestroySampler(sd.vkDevice, sd.linearSampler, nullptr);
        if (sd.bufIn)         vkDestroyBuffer(sd.vkDevice, sd.bufIn, nullptr);
        if (sd.bufOut)        vkDestroyBuffer(sd.vkDevice, sd.bufOut, nullptr);
        if (sd.importedMem)   vkFreeMemory(sd.vkDevice, sd.importedMem, nullptr);
        if (sd.ownsVkDevice) {
            vkDestroyDevice(sd.vkDevice, nullptr);
            if (sd.vkInstance != VK_NULL_HANDLE) vkDestroyInstance(sd.vkInstance, nullptr);
        }
    }
    if (sd.daemonSock >= 0) {
        SfVrReq idleReq = {SF_VR_PROTO_MAGIC, SF_VR_OP_IDLE, 0, 0, 0, 0, 0, 0};
        SfVrResp idleResp = {};
        sendExact(sd.daemonSock, &idleReq, sizeof(idleReq));
        recvExact(sd.daemonSock, &idleResp, sizeof(idleResp));
        close(sd.daemonSock);
    }
    if (sd.dmabufFd >= 0) close(sd.dmabufFd);
    return id.nextDestroySession ? id.nextDestroySession(session) : XR_SUCCESS;
}

static bool classifyColorFormat(
    bool isGles, int64_t rawFmt, VkFormat& vkAppFmt, VkFormat& sampleUnormFmt,
    uint32_t& glInternalFmt, bool& swapRB, bool& isSrgb, bool& supportsComputePack
) {
    supportsComputePack = false;
    if (isGles) {
        switch (static_cast<uint32_t>(rawFmt)) {
            case kGlSrgb8Alpha8:
                vkAppFmt = VK_FORMAT_R8G8B8A8_SRGB;
                sampleUnormFmt = VK_FORMAT_R8G8B8A8_UNORM;
                glInternalFmt = kGlSrgb8Alpha8;
                swapRB = false;
                isSrgb = true;
                supportsComputePack = true;
                return true;
            case kGlRgba8:
                vkAppFmt = VK_FORMAT_R8G8B8A8_UNORM;
                sampleUnormFmt = VK_FORMAT_R8G8B8A8_UNORM;
                glInternalFmt = kGlRgba8;
                swapRB = false;
                isSrgb = false;
                supportsComputePack = true;
                return true;
            default:
                return false;
        }
    }
    VkFormat fmt = static_cast<VkFormat>(rawFmt);
    vkAppFmt = fmt;
    glInternalFmt = 0;
    switch (fmt) {
        case VK_FORMAT_R8G8B8A8_UNORM:
            sampleUnormFmt = VK_FORMAT_R8G8B8A8_UNORM; swapRB = false; isSrgb = false; supportsComputePack = true; return true;
        case VK_FORMAT_R8G8B8A8_SRGB:
            sampleUnormFmt = VK_FORMAT_R8G8B8A8_UNORM; swapRB = false; isSrgb = true;  supportsComputePack = true; return true;
        case VK_FORMAT_B8G8R8A8_UNORM:
            sampleUnormFmt = VK_FORMAT_B8G8R8A8_UNORM; swapRB = true;  isSrgb = false; supportsComputePack = true; return true;
        case VK_FORMAT_B8G8R8A8_SRGB:
            sampleUnormFmt = VK_FORMAT_B8G8R8A8_UNORM; swapRB = true;  isSrgb = true;  supportsComputePack = true; return true;
        case VK_FORMAT_R16G16B16A16_SFLOAT:
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
            sampleUnormFmt = fmt; swapRB = false; isSrgb = false; supportsComputePack = false; return true;
        default:
            return false;
    }
}

static void registerPassthroughSwapchain(
    XrSession session, XrSwapchain appSc, const XrSwapchainCreateInfo* ci,
    const InstanceData& id, bool isGles, const VkImage* knownVkImgs = nullptr, uint32_t knownCount = 0u
) {
    SwapchainData sc = {};
    sc.used = true;
    sc.session = session;
    sc.appHandle = appSc;
    sc.compSwapchain = appSc;
    sc.upscaled = false;
    if (ci) {
        sc.lowW = ci->width;
        sc.lowH = ci->height;
        sc.outW = ci->width;
        sc.outH = ci->height;
        sc.arraySize = ci->arraySize;
    }
    if (!isGles && ci && (ci->usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) != 0) {
        if (knownVkImgs && knownCount > 0u && knownCount <= kMaxScImages) {
            sc.imgCount = knownCount;
            for (uint32_t i = 0; i < knownCount; ++i) sc.lowImages[i] = knownVkImgs[i];
        } else if (id.nextEnumSwapchainImages) {
            uint32_t cnt = 0u;
            if (id.nextEnumSwapchainImages(appSc, 0, &cnt, nullptr) == XR_SUCCESS &&
                cnt > 0u && cnt <= kMaxScImages) {
                XrSwapchainImageVulkanKHR vkImgs[kMaxScImages] = {};
                for (uint32_t i = 0; i < cnt; ++i) {
                    vkImgs[i] = {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR, nullptr, VK_NULL_HANDLE};
                }
                if (id.nextEnumSwapchainImages(appSc, cnt, &cnt,
                                               reinterpret_cast<XrSwapchainImageBaseHeader*>(vkImgs)) == XR_SUCCESS) {
                    sc.imgCount = cnt;
                    for (uint32_t i = 0; i < cnt; ++i) sc.lowImages[i] = vkImgs[i].image;
                }
            }
        }
    }
    SpinGuard lk;
    for (uint32_t i = 0; i < kMaxSwapchains; ++i) {
        if (!gSwapchains[i].used) {
            gSwapchains[i] = sc;
            break;
        }
    }
#ifndef SF_ANDROID_BIONIC
    if (sc.imgCount > 0u) {
        rebuildSessionSwapchainRingLocked(session, findSession(session));
    }
#endif
}

static XrResult XRAPI_CALL layer_xrCreateSwapchain(
    XrSession session, const XrSwapchainCreateInfo* createInfo, XrSwapchain* swapchain
) {
    SessionData* sPtrOrig = nullptr;
    SessionData sd = {};
    InstanceData id = {};
    {
        SpinGuard lk;
        sPtrOrig = findSession(session);
        if (!sPtrOrig) return XR_ERROR_HANDLE_INVALID;
        sd = *sPtrOrig;
        InstanceData* iPtr = findInstance(sd.instance);
        if (!iPtr) return XR_ERROR_HANDLE_INVALID;
        id = *iPtr;
    }

    VkFormat appFmt = VK_FORMAT_R8G8B8A8_UNORM;
    VkFormat sampleUnormFmt = VK_FORMAT_R8G8B8A8_UNORM;
    uint32_t glInternalFmt = 0;
    bool swapRB = false, isSrgb = false, supportsComputePack = false;
    bool fmtOk = classifyColorFormat(sd.isGles, createInfo->format, appFmt, sampleUnormFmt,
                                     glInternalFmt, swapRB, isSrgb, supportsComputePack);
    supportsComputePack = supportsComputePack &&
                          (createInfo->width % 4 == 0) && (createInfo->height % 4 == 0);

    uint32_t maxLowDim = sd.fullEyeMode ? 1024u : 5760u;
    bool eligible = (sd.vkDevice != VK_NULL_HANDLE) &&
                    (sd.dispMode != DISP_OFF) &&
                    fmtOk &&
                    (createInfo->usageFlags & XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) &&
                    (createInfo->arraySize >= 1 && createInfo->arraySize <= kMaxArrayLayers) &&
                    createInfo->sampleCount == 1 && createInfo->faceCount == 1 &&
                    (createInfo->width >= 64u) && (createInfo->height >= 64u) &&
                    (createInfo->width <= maxLowDim) && (createInfo->height <= maxLowDim);

    if (!eligible) {
        SF_LOGI("Pass-through swapchain: %ux%u fmt=%lld sample=%u array=%u",
                createInfo->width, createInfo->height, static_cast<long long>(createInfo->format),
                createInfo->sampleCount, createInfo->arraySize);
        XrResult r = id.nextCreateSwapchain(session, createInfo, swapchain);
        if (r == XR_SUCCESS) {
            registerPassthroughSwapchain(session, *swapchain, createInfo, id, sd.isGles);
        }
        return r;
    }

    // Dual-real-swapchain virtualization:
    // 1. Create a REAL runtime low-res XrSwapchain (`appSc`) returned directly to the game so
    //    XrCompositionLayerQuad UI layers, mode=passthru, xrUpdateSwapchainFB, and Valve's
    //    libVkLayer_VALVE_fdm_injection.so all see a genuine runtime XrSwapchain handle!
    XrSwapchainCreateInfo appCi = *createInfo;
    if (!sd.isGles) {
        appCi.usageFlags |= XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    }
    XrSwapchain appSc = nullptr;
    XrResult r = id.nextCreateSwapchain(session, &appCi, &appSc);
    if (r != XR_SUCCESS && !sd.isGles && (appCi.usageFlags != createInfo->usageFlags)) {
        // Runtime rejected SAMPLED_BIT on this swapchain -> fall back to pure passthrough cleanly!
        r = id.nextCreateSwapchain(session, createInfo, swapchain);
        if (r == XR_SUCCESS) {
            registerPassthroughSwapchain(session, *swapchain, createInfo, id, sd.isGles);
        }
        return r;
    }
    if (r != XR_SUCCESS) return r;

    uint32_t appImgCount = 0;
    id.nextEnumSwapchainImages(appSc, 0, &appImgCount, nullptr);
    if (appImgCount == 0 || appImgCount > kMaxScImages) {
        id.nextDestroySwapchain(appSc);
        return XR_ERROR_RUNTIME_FAILURE;
    }

    XrSwapchainImageVulkanKHR appVkImgs[kMaxScImages] = {};
    XrSwapchainImageOpenGLESKHR appGlImgs[kMaxScImages] = {};
    VkImage rawAppVkImgs[kMaxScImages] = {};
    if (sd.isGles) {
        for (uint32_t i = 0; i < appImgCount; i++) {
            appGlImgs[i] = {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR, nullptr, 0};
        }
        id.nextEnumSwapchainImages(appSc, appImgCount, &appImgCount, reinterpret_cast<XrSwapchainImageBaseHeader*>(appGlImgs));
    } else {
        for (uint32_t i = 0; i < appImgCount; i++) {
            appVkImgs[i] = {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR, nullptr, VK_NULL_HANDLE};
        }
        id.nextEnumSwapchainImages(appSc, appImgCount, &appImgCount, reinterpret_cast<XrSwapchainImageBaseHeader*>(appVkImgs));
        for (uint32_t i = 0; i < appImgCount; i++) rawAppVkImgs[i] = appVkImgs[i].image;
    }

    // 2. Create REAL runtime high-res compositor XrSwapchain (`compSc`)
    XrSwapchainCreateInfo compCi = *createInfo;
    bool isSbsAtlas = (createInfo->arraySize == 1 && createInfo->width >= (createInfo->height * 3u) / 2u);
    uint32_t maxCompW = (!sd.fullEyeMode && id.origRecW > 0) ? (isSbsAtlas ? (2u * id.origRecW) : id.origRecW) : 0u;
    uint32_t maxCompH = (!sd.fullEyeMode && id.origRecH > 0) ? id.origRecH : 0u;

    if (maxCompW > 0 && maxCompH > 0 && createInfo->width >= maxCompW && createInfo->height >= maxCompH) {
        // Swapchain is already at or above the compositor's target eye resolution (e.g. UE5 splash/UI
        // or vr.PixelDensity >= 1.0): pass appSc through directly with zero oversized compSc allocation!
        *swapchain = appSc;
        registerPassthroughSwapchain(session, appSc, createInfo, id, sd.isGles, rawAppVkImgs, appImgCount);
        return XR_SUCCESS;
    }

    if (!sd.fullEyeMode && id.scaledRecW > 0 &&
        createInfo->width == id.scaledRecW && createInfo->height == id.scaledRecH) {
        compCi.width = id.origRecW;
        compCi.height = id.origRecH;
    } else if (!sd.fullEyeMode && createInfo->arraySize == 1 && id.scaledRecW > 0 &&
               createInfo->width == 2u * id.scaledRecW && createInfo->height == id.scaledRecH) {
        // Side-by-side stereo atlas swapchain
        compCi.width = 2u * id.origRecW;
        compCi.height = id.origRecH;
    } else {
        float s = (!sd.fullEyeMode && id.renderScale >= 0.35f && id.renderScale <= 1.00f)
                      ? id.renderScale
                      : 0.50f;
        compCi.width  = ((static_cast<uint32_t>(static_cast<float>(createInfo->width)  / s + 0.5f) + 1u) / 2u) * 2u;
        compCi.height = ((static_cast<uint32_t>(static_cast<float>(createInfo->height) / s + 0.5f) + 1u) / 2u) * 2u;
        if (maxCompW > 0 && compCi.width > maxCompW) compCi.width = maxCompW;
        if (maxCompH > 0 && compCi.height > maxCompH) compCi.height = maxCompH;
    }
    if (!sd.isGles) {
        compCi.usageFlags |= XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    }

    XrSwapchain compSc = nullptr;
    r = id.nextCreateSwapchain(session, &compCi, &compSc);
    if (r != XR_SUCCESS) {
        // Keep appSc alive as passthrough if high-res allocation fails
        *swapchain = appSc;
        registerPassthroughSwapchain(session, appSc, createInfo, id, sd.isGles, rawAppVkImgs, appImgCount);
        return XR_SUCCESS;
    }

    uint32_t compImgCount = 0;
    id.nextEnumSwapchainImages(compSc, 0, &compImgCount, nullptr);
    if (compImgCount == 0 || compImgCount > kMaxScImages) {
        id.nextDestroySwapchain(compSc);
        id.nextDestroySwapchain(appSc);
        return XR_ERROR_RUNTIME_FAILURE;
    }

    XrSwapchainImageVulkanKHR compVkImgs[kMaxScImages] = {};
    XrSwapchainImageOpenGLESKHR compGlImgs[kMaxScImages] = {};
    if (sd.isGles) {
        for (uint32_t i = 0; i < compImgCount; i++) {
            compGlImgs[i] = {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR, nullptr, 0};
        }
        id.nextEnumSwapchainImages(compSc, compImgCount, &compImgCount, reinterpret_cast<XrSwapchainImageBaseHeader*>(compGlImgs));
    } else {
        for (uint32_t i = 0; i < compImgCount; i++) {
            compVkImgs[i] = {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR, nullptr, VK_NULL_HANDLE};
        }
        id.nextEnumSwapchainImages(compSc, compImgCount, &compImgCount, reinterpret_cast<XrSwapchainImageBaseHeader*>(compVkImgs));
    }

    SwapchainData sc = {};
    sc.used = true;
    sc.session = session;
    sc.appHandle = appSc;
    sc.compSwapchain = compSc;
    sc.upscaled = true;
    sc.supportsComputePack = supportsComputePack;
    sc.computeStagingReady = false;
    sc.ownsLowVkImages = false;
    sc.lowW = createInfo->width;
    sc.lowH = createInfo->height;
    sc.outW = compCi.width;
    sc.outH = compCi.height;
    sc.arraySize = createInfo->arraySize;
    sc.imgCount = appImgCount;
    sc.compImgCount = compImgCount;
    sc.glInternalFormat = glInternalFmt;
    sc.appFormat = appFmt;
    sc.sampleUnormFormat = sampleUnormFmt;
    sc.swapRB = swapRB;
    sc.isSrgb = isSrgb;

    for (uint32_t i = 0; i < appImgCount; i++) {
        if (sd.isGles) sc.lowGlTex[i] = appGlImgs[i].image;
        else           sc.lowImages[i] = appVkImgs[i].image;
    }
    for (uint32_t i = 0; i < compImgCount; i++) {
        if (sd.isGles) sc.compGlTex[i] = compGlImgs[i].image;
        else           sc.compImages[i] = compVkImgs[i].image;
    }

    if (!sd.isGles && sd.plGfx != VK_NULL_HANDLE && sd.modGfxVert != VK_NULL_HANDLE && sd.modGfxFrag != VK_NULL_HANDLE) {
        VkAttachmentDescription colorAtt = {};
        colorAtt.format = appFmt;
        colorAtt.samples = VK_SAMPLE_COUNT_1_BIT;
        colorAtt.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        colorAtt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        colorAtt.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        colorAtt.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        colorAtt.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        colorAtt.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        VkAttachmentReference colorRef = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription subpass = {};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments = &colorRef;

        VkSubpassDependency deps[2] = {};
        deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
        deps[0].dstSubpass = 0;
        deps[0].srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        deps[0].srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;

        deps[1].srcSubpass = 0;
        deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
        deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        deps[1].dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        deps[1].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_MEMORY_READ_BIT;

        VkRenderPassCreateInfo rpCi = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0, 1, &colorAtt, 1, &subpass, 2, deps};
        VkAttachmentDescription loadAtt = colorAtt;
        loadAtt.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        loadAtt.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        VkRenderPassCreateInfo rpLoadCi = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, nullptr, 0, 1, &loadAtt, 1, &subpass, 2, deps};

        if (vkCreateRenderPass(sd.vkDevice, &rpCi, nullptr, &sc.gfxRenderPass) == VK_SUCCESS) {
            vkCreateRenderPass(sd.vkDevice, &rpLoadCi, nullptr, &sc.gfxLoadRenderPass);

            VkPipelineShaderStageCreateInfo stages[2] = {
                {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT,   sd.modGfxVert, "main", nullptr},
                {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, sd.modGfxFrag, "main", nullptr},
            };
            VkPipelineVertexInputStateCreateInfo viCi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0, 0, nullptr, 0, nullptr};
            VkPipelineInputAssemblyStateCreateInfo iaCi = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
            VkPipelineViewportStateCreateInfo vpCi = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1, nullptr};
            VkPipelineRasterizationStateCreateInfo rsCi = {};
            rsCi.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
            rsCi.polygonMode = VK_POLYGON_MODE_FILL;
            rsCi.cullMode = VK_CULL_MODE_NONE;
            rsCi.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            rsCi.lineWidth = 1.0f;
            VkPipelineMultisampleStateCreateInfo msCi = {};
            msCi.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
            msCi.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            VkPipelineColorBlendAttachmentState cbAtt = {};
            cbAtt.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
            VkPipelineColorBlendStateCreateInfo cbCi = {};
            cbCi.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
            cbCi.attachmentCount = 1;
            cbCi.pAttachments = &cbAtt;
            VkDynamicState dynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
            VkPipelineDynamicStateCreateInfo dynCi = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 2, dynStates};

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
            gpCi.pDynamicState = &dynCi;
            gpCi.layout = sd.plGfx;
            gpCi.renderPass = sc.gfxRenderPass;
            gpCi.subpass = 0;
            vkCreateGraphicsPipelines(sd.vkDevice, VK_NULL_HANDLE, 1, &gpCi, nullptr, &sc.gfxPipeline);
            if (sc.gfxLoadRenderPass != VK_NULL_HANDLE) {
                gpCi.renderPass = sc.gfxLoadRenderPass;
                vkCreateGraphicsPipelines(sd.vkDevice, VK_NULL_HANDLE, 1, &gpCi, nullptr, &sc.gfxLoadPipeline);
                gpCi.renderPass = sc.gfxRenderPass;
            }

            // Build specialized peripheral (kSpecMode=0) and foveal (kSpecMode=1..3) pipelines so peripheral tiles
            // run a 4-GPR 1-tap shader with zero matrix math and foveal tiles compile only the active algorithm!
            VkSpecializationMapEntry specMap = {0u, 0u, sizeof(int32_t)};
            auto buildSpecPipe = [&](int32_t specMode, VkPipeline* outPipe) {
                VkSpecializationInfo specInfo = {1u, &specMap, sizeof(specMode), &specMode};
                stages[1].pSpecializationInfo = &specInfo;
                vkCreateGraphicsPipelines(sd.vkDevice, VK_NULL_HANDLE, 1, &gpCi, nullptr, outPipe);
                stages[1].pSpecializationInfo = nullptr;
            };
            buildSpecPipe(0, &sc.pipePeriphBilinear);
            buildSpecPipe(1, &sc.pipeFoveaSgsr1);
            buildSpecPipe(2, &sc.pipeFoveaCrisp);
            buildSpecPipe(3, &sc.pipeFoveaCatmull);
        }

        // Bind exact appFormat views on real appSwapchain VkImages (preserves Adreno UBWC + avoids double-sRGB gamma!)
        for (uint32_t i = 0; i < appImgCount; i++) {
            for (uint32_t layer = 0; layer < sc.arraySize; layer++) {
                VkImageViewCreateInfo glvCi = {};
                glvCi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
                glvCi.image = sc.lowImages[i];
                glvCi.viewType = VK_IMAGE_VIEW_TYPE_2D;
                glvCi.format = appFmt;
                glvCi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1};
                if (vkCreateImageView(sd.vkDevice, &glvCi, nullptr, &sc.gfxLowViews[i][layer]) == VK_SUCCESS &&
                    sc.gfxRenderPass != VK_NULL_HANDLE && sd.dslGfx != VK_NULL_HANDLE) {
                    VkDescriptorSetAllocateInfo dsAiG = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, sd.descPool, 1, &sd.dslGfx};
                    if (vkAllocateDescriptorSets(sd.vkDevice, &dsAiG, &sc.dsGfx[i][layer]) == VK_SUCCESS) {
                        VkDescriptorImageInfo diGfx = {sd.linearSampler, sc.gfxLowViews[i][layer], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                        VkWriteDescriptorSet wG = {
                            VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sc.dsGfx[i][layer], 0, 0, 1,
                            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &diGfx, nullptr, nullptr
                        };
                        vkUpdateDescriptorSets(sd.vkDevice, 1, &wG, 0, nullptr);
                    }
                }
            }
        }

        for (uint32_t i = 0; i < compImgCount; i++) {
            for (uint32_t layer = 0; layer < sc.arraySize; layer++) {
                VkImageViewCreateInfo cvCi = {};
                cvCi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
                cvCi.image = sc.compImages[i];
                cvCi.viewType = VK_IMAGE_VIEW_TYPE_2D;
                cvCi.format = appFmt;
                cvCi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1};
                if (sc.gfxRenderPass != VK_NULL_HANDLE &&
                    vkCreateImageView(sd.vkDevice, &cvCi, nullptr, &sc.compViews[i][layer]) == VK_SUCCESS) {
                    VkFramebufferCreateInfo fbCi = {
                        VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, nullptr, 0,
                        sc.gfxRenderPass, 1, &sc.compViews[i][layer], sc.outW, sc.outH, 1
                    };
                    vkCreateFramebuffer(sd.vkDevice, &fbCi, nullptr, &sc.compFbos[i][layer]);
                }
            }
        }
        // Per XR_KHR_vulkan_enable, the OpenXR runtime owns transitioning appSc images to
        // VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL on xrWaitSwapchainImage; do not submit on
        // sd.vkQueue from xrCreateSwapchain (which violates VkQueue external sync with DXVK
        // and triggers VK_LAYER_VALVE_rpo's NULL read_uses barrier-elimination crash).
    }

    *swapchain = appSc;
    {
        SpinGuard lk;
        SessionData* sLive = findSession(session);
        if (sLive) {
            sLive->lastAppW = sc.lowW;
            sLive->lastAppH = sc.lowH;
            sLive->lastOutW = sc.outW;
            sLive->lastOutH = sc.outH;
            sLive->lastArraySize = sc.arraySize;
        }
        for (uint32_t i = 0; i < kMaxSwapchains; i++) {
            if (!gSwapchains[i].used) {
                gSwapchains[i] = sc;
                break;
            }
        }
#ifndef SF_ANDROID_BIONIC
        if (sc.imgCount > 0u) {
            rebuildSessionSwapchainRingLocked(session, sLive);
        }
#endif
    }
    SF_LOGI("Created dual-real upscaled swapchain (gles=%d): %ux%u (array=%u) -> %ux%u",
            sd.isGles ? 1 : 0, sc.lowW, sc.lowH, sc.arraySize, sc.outW, sc.outH);
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL layer_xrDestroySwapchain(XrSwapchain swapchain) {
    SwapchainData sc = {};
    SessionData sd = {};
    InstanceData id = {};
    {
        SpinGuard lk;
        SwapchainData* scPtr = findSwapchain(swapchain);
        if (!scPtr) return XR_ERROR_HANDLE_INVALID;
        sc = *scPtr;
        *scPtr = SwapchainData{};
        SessionData* sPtr = findSession(sc.session);
        if (sPtr) {
            for (uint32_t k = 0u; k < sc.imgCount; ++k) {
                uint64_t dh = reinterpret_cast<uint64_t>(sc.lowImages[k]);
                if (dh == 0ULL) continue;
                if (sPtr->lastSubmitImg[0] == dh) sPtr->lastSubmitImg[0] = 0ULL;
                if (sPtr->lastSubmitImg[1] == dh) sPtr->lastSubmitImg[1] = 0ULL;
            }
#ifndef SF_ANDROID_BIONIC
            rebuildSessionSwapchainRingLocked(sc.session, sPtr);
#endif
            sd = *sPtr;
            InstanceData* iPtr = findInstance(sd.instance);
            if (iPtr) id = *iPtr;
        }
    }
    if (sc.upscaled && sd.vkDevice != VK_NULL_HANDLE) {
        if (sd.isGles && sc.computeStagingReady) {
            GlesContextScope glScope(sd);
            if (glScope.valid) {
                sd.gl.Finish();
                for (uint32_t l = 0; l < sc.arraySize; l++) {
                    if (sc.stagingOutGlTex[l]) sd.gl.DeleteTextures(1, &sc.stagingOutGlTex[l]);
                    if (sc.stagingOutGlMem[l]) sd.gl.DeleteMemoryObjectsEXT(1, &sc.stagingOutGlMem[l]);
                }
                for (uint32_t i = 0; i < sc.imgCount; i++) {
                    if (sc.bridgeLowGlTex[i]) sd.gl.DeleteTextures(1, &sc.bridgeLowGlTex[i]);
                    if (sc.lowGlMem[i])       sd.gl.DeleteMemoryObjectsEXT(1, &sc.lowGlMem[i]);
                }
            }
        }
        vkDeviceWaitIdle(sd.vkDevice);
        for (uint32_t l = 0; l < sc.arraySize; l++) {
            if (sc.stagingOutView[l]) vkDestroyImageView(sd.vkDevice, sc.stagingOutView[l], nullptr);
            if (sc.stagingOutImg[l])  vkDestroyImage(sd.vkDevice, sc.stagingOutImg[l], nullptr);
            if (sc.stagingOutMem[l])  vkFreeMemory(sd.vkDevice, sc.stagingOutMem[l], nullptr);
        }
        for (uint32_t i = 0; i < sc.compImgCount; i++) {
            for (uint32_t l = 0; l < sc.arraySize; l++) {
                if (sc.compFbos[i][l])  vkDestroyFramebuffer(sd.vkDevice, sc.compFbos[i][l], nullptr);
                if (sc.compViews[i][l]) vkDestroyImageView(sd.vkDevice, sc.compViews[i][l], nullptr);
            }
        }
        for (uint32_t i = 0; i < sc.imgCount; i++) {
            for (uint32_t l = 0; l < sc.arraySize; l++) {
                if (sc.gfxLowViews[i][l]) vkDestroyImageView(sd.vkDevice, sc.gfxLowViews[i][l], nullptr);
                if (sc.lowViews[i][l])    vkDestroyImageView(sd.vkDevice, sc.lowViews[i][l], nullptr);
            }
            if (sc.ownsLowVkImages) {
                if (sc.lowImages[i]) vkDestroyImage(sd.vkDevice, sc.lowImages[i], nullptr);
                if (sc.lowMems[i])   vkFreeMemory(sd.vkDevice, sc.lowMems[i], nullptr);
            }
        }
        if (sc.pipeFoveaCatmull)   vkDestroyPipeline(sd.vkDevice, sc.pipeFoveaCatmull, nullptr);
        if (sc.pipeFoveaCrisp)     vkDestroyPipeline(sd.vkDevice, sc.pipeFoveaCrisp, nullptr);
        if (sc.pipeFoveaSgsr1)     vkDestroyPipeline(sd.vkDevice, sc.pipeFoveaSgsr1, nullptr);
        if (sc.pipePeriphBilinear) vkDestroyPipeline(sd.vkDevice, sc.pipePeriphBilinear, nullptr);
        if (sc.gfxLoadPipeline)    vkDestroyPipeline(sd.vkDevice, sc.gfxLoadPipeline, nullptr);
        if (sc.gfxPipeline)        vkDestroyPipeline(sd.vkDevice, sc.gfxPipeline, nullptr);
        if (sc.gfxLoadRenderPass) vkDestroyRenderPass(sd.vkDevice, sc.gfxLoadRenderPass, nullptr);
        if (sc.gfxRenderPass)     vkDestroyRenderPass(sd.vkDevice, sc.gfxRenderPass, nullptr);
    }
    if (id.nextDestroySwapchain) {
        if (sc.compSwapchain && sc.compSwapchain != sc.appHandle) {
            id.nextDestroySwapchain(sc.compSwapchain);
        }
        return id.nextDestroySwapchain(sc.appHandle);
    }
    return XR_SUCCESS;
}

static XrResult XRAPI_CALL layer_xrEnumerateSwapchainImages(
    XrSwapchain swapchain, uint32_t imageCapacityInput, uint32_t* imageCountOutput, XrSwapchainImageBaseHeader* images
) {
    PFN_xrEnumerateSwapchainImages nextFn = nullptr;
    {
        SpinGuard lk;
        SwapchainData* scPtr = findSwapchain(swapchain);
        if (!scPtr) return XR_ERROR_HANDLE_INVALID;
        SessionData* sPtr = findSession(scPtr->session);
        InstanceData* iPtr = sPtr ? findInstance(sPtr->instance) : nullptr;
        if (iPtr) nextFn = iPtr->nextEnumSwapchainImages;
    }
    return nextFn ? nextFn(swapchain, imageCapacityInput, imageCountOutput, images) : XR_ERROR_HANDLE_INVALID;
}

static XrResult XRAPI_CALL layer_xrAcquireSwapchainImage(
    XrSwapchain swapchain, const XrSwapchainImageAcquireInfo* acquireInfo, uint32_t* index
) {
    PFN_xrAcquireSwapchainImage nextFn = nullptr;
    bool trackIdx = false;
    {
        SpinGuard lk;
        SwapchainData* scPtr = findSwapchain(swapchain);
        if (!scPtr) return XR_ERROR_HANDLE_INVALID;
        trackIdx = scPtr->upscaled || scPtr->imgCount > 0u;
        SessionData* sPtr = findSession(scPtr->session);
        InstanceData* iPtr = sPtr ? findInstance(sPtr->instance) : nullptr;
        if (iPtr) nextFn = iPtr->nextAcquireSwapchainImage;
    }
    if (!nextFn) return XR_ERROR_HANDLE_INVALID;
    XrResult res = nextFn(swapchain, acquireInfo, index);
    if (res == XR_SUCCESS && trackIdx && index) {
        SpinGuard lk;
        SwapchainData* scPtr = findSwapchain(swapchain);
        if (scPtr) {
            scPtr->acqQueue[scPtr->acqTail % kMaxScImages] = *index;
            scPtr->acqTail++;
        }
    }
    return res;
}

static XrResult XRAPI_CALL layer_xrWaitSwapchainImage(
    XrSwapchain swapchain, const XrSwapchainImageWaitInfo* waitInfo
) {
    // CRITICAL: Release SpinGuard BEFORE potentially blocking in nextWaitSwapchainImage!
    PFN_xrWaitSwapchainImage nextFn = nullptr;
    {
        SpinGuard lk;
        SwapchainData* scPtr = findSwapchain(swapchain);
        if (!scPtr) return XR_ERROR_HANDLE_INVALID;
        SessionData* sPtr = findSession(scPtr->session);
        InstanceData* iPtr = sPtr ? findInstance(sPtr->instance) : nullptr;
        if (iPtr) nextFn = iPtr->nextWaitSwapchainImage;
    }
    return nextFn ? nextFn(swapchain, waitInfo) : XR_ERROR_HANDLE_INVALID;
}

static XrResult XRAPI_CALL layer_xrReleaseSwapchainImage(
    XrSwapchain swapchain, const XrSwapchainImageReleaseInfo* releaseInfo
) {
    PFN_xrReleaseSwapchainImage nextFn = nullptr;
    bool trackIdx = false;
    {
        SpinGuard lk;
        SwapchainData* scPtr = findSwapchain(swapchain);
        if (!scPtr) return XR_ERROR_HANDLE_INVALID;
        trackIdx = scPtr->upscaled || scPtr->imgCount > 0u;
        SessionData* sPtr = findSession(scPtr->session);
        InstanceData* iPtr = sPtr ? findInstance(sPtr->instance) : nullptr;
        if (iPtr) nextFn = iPtr->nextReleaseSwapchainImage;
    }
    if (!nextFn) return XR_ERROR_HANDLE_INVALID;
    XrResult res = nextFn(swapchain, releaseInfo);
    if (res == XR_SUCCESS && trackIdx) {
        SpinGuard lk;
        SwapchainData* scPtr = findSwapchain(swapchain);
        if (scPtr && scPtr->acqHead != scPtr->acqTail) {
            scPtr->lastReleasedIdx = scPtr->acqQueue[scPtr->acqHead % kMaxScImages];
            scPtr->acqHead++;
        }
    }
    return res;
}

static bool readFreshGazeBrokerPacket(const char* brokerPath, SfGazeBrokerPacket& outPkt) {
    if (!brokerPath || !brokerPath[0]) return false;
    const uint64_t nowNs = nowMonoNs();

    static volatile int sOxrBrokerLock = 0;
    auto lockB = []() {
        while (__atomic_test_and_set(&sOxrBrokerLock, __ATOMIC_ACQUIRE)) {}
    };
    auto unlockB = []() {
        __atomic_clear(&sOxrBrokerLock, __ATOMIC_RELEASE);
    };
    static const SfGazeBrokerPacket* sBrokerShm = nullptr;
    static char sBrokerMappedPath[280] = {};
    static uint64_t sLastOpenAttemptNs = 0ULL;

    SfGazeBrokerPacket pkt = {};
    bool haveCached = false;
    lockB();
    if (sBrokerShm != nullptr && strcmp(sBrokerMappedPath, brokerPath) == 0) {
        haveCached = (sfReadGazeBrokerPacket(sBrokerShm, pkt) && sfIsGazeBrokerPacketFresh(pkt, nowNs));
    }
    unlockB();
    if (haveCached) {
        outPkt = pkt;
        return true;
    }

    bool canTryOpen = false;
    lockB();
    if (sLastOpenAttemptNs == 0ULL || nowNs < sLastOpenAttemptNs ||
        (nowNs - sLastOpenAttemptNs) >= 200000000ULL || strcmp(sBrokerMappedPath, brokerPath) != 0) {
        sLastOpenAttemptNs = nowNs;
        canTryOpen = true;
    }
    unlockB();
    if (!canTryOpen) return false;

    int fd = open(brokerPath, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    long fsz = static_cast<long>(lseek(fd, 0, SEEK_END));
    if (fsz >= static_cast<long>(sizeof(SfGazeBrokerPacket))) {
        void* mp = mmap(nullptr, sizeof(SfGazeBrokerPacket), PROT_READ, MAP_SHARED, fd, 0);
        if (mp != MAP_FAILED && mp != nullptr) {
            close(fd);
            auto* newShm = static_cast<const SfGazeBrokerPacket*>(mp);
            bool freshNew = false;
            lockB();
            const SfGazeBrokerPacket* oldShm = sBrokerShm;
            sBrokerShm = newShm;
            strncpy(sBrokerMappedPath, brokerPath, sizeof(sBrokerMappedPath) - 1);
            sBrokerMappedPath[sizeof(sBrokerMappedPath) - 1] = '\0';
            freshNew = (sfReadGazeBrokerPacket(newShm, pkt) && sfIsGazeBrokerPacketFresh(pkt, nowNs));
            unlockB();
            if (oldShm != nullptr) {
                munmap(const_cast<SfGazeBrokerPacket*>(oldShm), sizeof(SfGazeBrokerPacket));
            }
            if (freshNew) {
                outPkt = pkt;
                return true;
            }
            return false;
        }
    }
    (void)lseek(fd, 0, SEEK_SET);
    ssize_t n = read(fd, &pkt, sizeof(pkt));
    close(fd);
    if (n != static_cast<ssize_t>(sizeof(pkt))) return false;
    if (!sfIsGazeBrokerPacketFresh(pkt, nowNs)) return false;
    outPkt = pkt;
    return true;
}

// Consumes Trusted Gaze Authority (`gaze_broker.bin` written by `sf_vr_hud` from pre-Usercal CDSP rays) FIRST.
// When a fresh `SF_GAZE_BROKER_FLAG_TRUSTED_AUTHORITY` packet is present, NEVER fall back to Valve's
// Usercal-poisoned `XR_META_foveation_eye_tracked` runtime extension; only use `nextGetFoveationEyeTrackedState`
// when no fresh trusted broker exists (e.g. standalone conformance bench without `sf_vr_hud`).
static void updateSessionEyeGaze(const InstanceData& id, XrSession session, SessionData& sd) {
    bool hwOk = false;
    float rawL[2] = {0.0f, 0.0f}, rawR[2] = {0.0f, 0.0f};
    if (sd.eyeTrackMode == 1) {
        SfGazeBrokerPacket pkt = {};
        const bool haveBroker = readFreshGazeBrokerPacket(sd.gazeBrokerPath, pkt);
        if (haveBroker && (pkt.brokerFlags & SF_GAZE_BROKER_FLAG_TRUSTED_AUTHORITY) != 0u) {
            sd.gaze.noteBrokerEpoch(pkt.calibEpochLo);
            if (pkt.hwValid != 0u && (pkt.brokerFlags & SF_GAZE_BROKER_FLAG_FORCE_NEUTRAL) == 0u &&
                __builtin_isfinite(pkt.leftNdc[0])  && __builtin_isfinite(pkt.leftNdc[1]) &&
                __builtin_isfinite(pkt.rightNdc[0]) && __builtin_isfinite(pkt.rightNdc[1]) &&
                __builtin_fabsf(pkt.leftNdc[0])  <= 1.5f && __builtin_fabsf(pkt.leftNdc[1])  <= 1.5f &&
                __builtin_fabsf(pkt.rightNdc[0]) <= 1.5f && __builtin_fabsf(pkt.rightNdc[1]) <= 1.5f) {
                rawL[0] = pkt.leftNdc[0];  rawL[1] = pkt.leftNdc[1];
                rawR[0] = pkt.rightNdc[0]; rawR[1] = pkt.rightNdc[1];
                hwOk = true;
                sd.gazeForceNeutral = false;
                float extraDeg = (pkt.protectionMarginDeg > 1.0f) ? (pkt.protectionMarginDeg - 1.0f) : 0.0f;
                if (extraDeg > 10.0f) extraDeg = 10.0f;
                sd.gazeProtectTanBonus = extraDeg * 0.01745329f;
            } else {
                // Eyes closed (>160 ms) / beyond IR tracker cone while Trusted Gaze Broker is authoritative:
                // Never fall back to Valve's runtime gaze, and never expand `roiHalfTan` to full-screen
                // or publish `FORCE_NEUTRAL` 1x1 VRS; hold last gaze (or `(0,0)` center) at normal ROI.
                hwOk = false;
                sd.gazeForceNeutral = false;
                sd.gazeProtectTanBonus = 0.0f;
                sd.gaze.blinkHoldFrames = 0;
            }
        } else {
            sd.gazeForceNeutral = false;
            sd.gazeProtectTanBonus = 0.0f;
            if (id.nextGetFoveationEyeTrackedState) {
                XrFoveationEyeTrackedStateMETA eyeState = {};
                eyeState.type = XR_TYPE_FOVEATION_EYE_TRACKED_STATE_META;
                if (id.nextGetFoveationEyeTrackedState(session, &eyeState) == XR_SUCCESS &&
                    (eyeState.flags & XR_FOVEATION_EYE_TRACKED_STATE_VALID_BIT_META) != 0ULL) {
                    // SteamVR vrclient.so (CSxrSession::GetFoveationEyeTrackedStateMETA @ 0x6a4d04)
                    // negates Y (`fneg s0, s0`, +Y down); negate back to +Y up for SfStereoGazeFilter!
                    rawL[0] =  eyeState.foveationCenter[0].x;
                    rawL[1] = -eyeState.foveationCenter[0].y;
                    rawR[0] =  eyeState.foveationCenter[1].x;
                    rawR[1] = -eyeState.foveationCenter[1].y;
                    hwOk = true;
                }
            }
            if (!hwOk && haveBroker && pkt.hwValid != 0u) {
                rawL[0] = pkt.leftNdc[0];  rawL[1] = pkt.leftNdc[1];
                rawR[0] = pkt.rightNdc[0]; rawR[1] = pkt.rightNdc[1];
                hwOk = true;
            }
        }
    } else {
        sd.gazeForceNeutral = false;
        sd.gazeProtectTanBonus = 0.0f;
    }
    sd.gaze.updateFrame(sd.eyeTrackMode, hwOk, rawL, rawR,
                        sd.synthGazeX, sd.synthGazeY, sd.eyeGeom);
#ifndef SF_ANDROID_BIONIC
    publishOxrSharedGaze(id, &sd, static_cast<uint32_t>(gStats.frames + 1u));
#endif
}

// XR_FB_composition_layer_image_layout (XR_TYPE_COMPOSITION_LAYER_IMAGE_LAYOUT_FB = 1000040000, VERTICAL_FLIP_BIT_FB = 0x1)
static bool hasProjectionVerticalFlipFB(const void* nextChain) {
    static constexpr XrStructureType kXrTypeImageLayoutFB = static_cast<XrStructureType>(1000040000);
    struct ImageLayoutFB {
        XrStructureType type;
        const void*     next;
        uint64_t        flags;
    };
    for (const auto* cur = reinterpret_cast<const XrBaseInStructure*>(nextChain); cur != nullptr; cur = cur->next) {
        if (cur->type == kXrTypeImageLayoutFB) {
            const auto* il = reinterpret_cast<const ImageLayoutFB*>(cur);
            return (il->flags & 1ULL) != 0ULL;
        }
    }
    return false;
}

// Synchronizes `eyeGeom[0..1]`, `lastSubmitImg[0..1]`, `lastSubmitEyeW/H`, `lastSubmitIsSbs`, and
// `lastSubmitBottomUp` from the primary stereo projection layer (used on BOTH `passthru` and 2-Pass paths).
static bool syncProjectionFrameMetadata(SessionData& sd, const XrFrameEndInfo* frameEndInfo, bool updatePassthruTelemetryDims) {
    if (!frameEndInfo || frameEndInfo->layerCount == 0 || !frameEndInfo->layers) return false;
    uint32_t layerCount = minI32(static_cast<int32_t>(frameEndInfo->layerCount), kMaxEndLayers);
    for (uint32_t li = 0; li < layerCount; ++li) {
        const XrCompositionLayerBaseHeader* hdr = frameEndInfo->layers[li];
        if (!hdr || hdr->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
        const auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(hdr);
        uint32_t vCount = static_cast<uint32_t>(minI32(static_cast<int32_t>(proj->viewCount), kMaxProjViews));
        if (vCount < 2u || !proj->views) continue;

        XrQuaternionf qHead = computeCyclopeanQuat(proj->views[0].pose.orientation, proj->views[1].pose.orientation);
        for (int e = 0; e < 2; ++e) {
            float viewR[9] = {};
            computeEyeToHeadMat(qHead, proj->views[e].pose.orientation, viewR);
            SfEyeGeometry& eg = sd.eyeGeom[e];
            eg.tanL = tanRad(proj->views[e].fov.angleLeft);
            eg.tanR = tanRad(proj->views[e].fov.angleRight);
            eg.tanD = tanRad(proj->views[e].fov.angleDown);
            eg.tanU = tanRad(proj->views[e].fov.angleUp);
            if (eg.tanR - eg.tanL < 1e-3f) { eg.tanL = -1.0f; eg.tanR = 1.0f; }
            if (eg.tanU - eg.tanD < 1e-3f) { eg.tanD = -1.0f; eg.tanU = 1.0f; }
            memcpy(eg.R, viewR, sizeof(eg.R));
            eg.valid = true;
        }

        sd.lastSubmitBottomUp = hasProjectionVerticalFlipFB(proj->next) ||
                                hasProjectionVerticalFlipFB(proj->views[0].next) ||
                                hasProjectionVerticalFlipFB(proj->views[1].next);
        sd.lastSubmitIsSbs = (proj->views[0].subImage.swapchain == proj->views[1].subImage.swapchain &&
                              proj->views[0].subImage.imageArrayIndex == proj->views[1].subImage.imageArrayIndex &&
                              proj->views[0].subImage.imageRect.offset.x != proj->views[1].subImage.imageRect.offset.x);

        int32_t ew = proj->views[0].subImage.imageRect.extent.width;
        int32_t eh = proj->views[0].subImage.imageRect.extent.height;
        if (ew > 0 && eh > 0) {
            sd.lastSubmitEyeW = static_cast<uint32_t>(ew);
            sd.lastSubmitEyeH = static_cast<uint32_t>(eh);
        }

        {
            SpinGuard lk;
            uint64_t ring[kMaxScImages] = {};
            uint32_t ringN = 0u;
            for (int e = 0; e < 2; ++e) {
                SwapchainData* scPtr = findSwapchain(proj->views[e].subImage.swapchain);
                if (scPtr && scPtr->imgCount > 0u) {
                    uint32_t idx = scPtr->lastReleasedIdx < scPtr->imgCount ? scPtr->lastReleasedIdx : 0u;
                    sd.lastSubmitImg[e] = reinterpret_cast<uint64_t>(scPtr->lowImages[idx]);
                    for (uint32_t k = 0u; k < scPtr->imgCount && ringN < kMaxScImages; ++k) {
                        uint64_t h = reinterpret_cast<uint64_t>(scPtr->lowImages[k]);
                        if (h == 0ULL) continue;
                        bool dup = false;
                        for (uint32_t j = 0u; j < ringN; ++j) {
                            if (ring[j] == h) { dup = true; break; }
                        }
                        if (!dup) ring[ringN++] = h;
                    }
                    if ((ew <= 0 || eh <= 0) && scPtr->lowW > 0u && scPtr->lowH > 0u && e == 0) {
                        sd.lastSubmitEyeW = sd.lastSubmitIsSbs ? (scPtr->lowW / 2u) : scPtr->lowW;
                        sd.lastSubmitEyeH = scPtr->lowH;
                    }
                    if (updatePassthruTelemetryDims && e == 0) {
                        if (sd.lastSubmitEyeW > 0u && sd.lastSubmitEyeH > 0u) {
                            sd.lastAppW = sd.lastSubmitEyeW;
                            sd.lastAppH = sd.lastSubmitEyeH;
                        } else if (scPtr->lowW > 0u && scPtr->lowH > 0u) {
                            sd.lastAppW = sd.lastSubmitIsSbs ? (scPtr->lowW / 2u) : scPtr->lowW;
                            sd.lastAppH = scPtr->lowH;
                        }
                        sd.lastArraySize = scPtr->arraySize;
                    }
                } else {
                    sd.lastSubmitImg[e] = 0ULL;
                }
            }
            if (ringN > 0u) {
                memcpy(sd.submitRingImgs, ring, sizeof(ring));
            }
        }
        return true;
    }
    return false;
}

static XrResult XRAPI_CALL layer_xrEndFrame(XrSession session, const XrFrameEndInfo* frameEndInfo) {
    double tFrame0 = nowMs();
    InstanceData id = {};
    SessionData* sdPtr = nullptr;
    {
        SpinGuard lk;
        sdPtr = findSession(session);
        if (!sdPtr) return XR_ERROR_HANDLE_INVALID;
        InstanceData* iPtr = findInstance(sdPtr->instance);
        if (!iPtr) return XR_ERROR_HANDLE_INVALID;
        id = *iPtr;
    }

    pollLiveConfig(*sdPtr, tFrame0);

    // mode=passthru / mode=off: submit real appSwapchain directly to vrclient.so with zero GPU upscale work!
    if (sdPtr->dispMode == DISP_PASSTHRU || sdPtr->dispMode == DISP_OFF) {
        sdPtr->lastUsedGlDirect = false;
        sdPtr->lastUsedVkDirect = false;
        sdPtr->lastGpuUpscaleMs = 0.0;
        syncProjectionFrameMetadata(*sdPtr, frameEndInfo, true);
        if (sdPtr->dispMode == DISP_PASSTHRU) {
            updateSessionEyeGaze(id, session, *sdPtr);
        }
        XrResult passthruRes = id.nextEndFrame(session, frameEndInfo);
        double tNow = nowMs();
        SfVrLayerStats snap = {};
        {
            SpinGuard lk;
            gStats.frames++;
            gStats.last_pack_ms = 0.0;
            gStats.last_cdsp_ms = 0.0;
            gStats.last_unpack_ms = 0.0;
            gStats.last_endframe_ms = tNow - tFrame0;
            snap = gStats;
        }
        flushTelemetry(*sdPtr, tNow, snap);
        return passthruRes;
    }

    if (!sdPtr->npuReady && (sdPtr->dispMode == DISP_NPU || sdPtr->dispMode == DISP_SPLIT) &&
        (tFrame0 - sdPtr->lastReconnectMs) >= 2000.0) {
        sdPtr->lastReconnectMs = tFrame0;
        attachDaemonUdmabuf(*sdPtr, true);
    }

    // When mode=npu / mode=split is requested without an active sf_vr_cdspd daemon, fall straight onto
    // fast 1-pass direct SGSR1 / SGSR1_SPLIT instead of wasting a compute + staging copy pass!
    int32_t effDispMode = sdPtr->dispMode;
    bool useCdspCompute = sdPtr->npuReady && (sdPtr->dispMode == DISP_NPU || sdPtr->dispMode == DISP_SPLIT || sdPtr->fullEyeMode);
    if (!useCdspCompute && (effDispMode == DISP_NPU || effDispMode == DISP_SPLIT)) {
        effDispMode = (effDispMode == DISP_SPLIT) ? DISP_SGSR1_SPLIT : DISP_SGSR1;
    }

    GlesContextScope glEndScope(*sdPtr);
    bool useDirectGles = sdPtr->isGles && glEndScope.valid && sdPtr->glDirectReady && !useCdspCompute;
    bool allowDirectVk = !sdPtr->isGles && !useCdspCompute;
    sdPtr->lastUsedGlDirect = useDirectGles;
    sdPtr->lastUsedVkDirect = false;
    bool asyncSem = !useDirectGles && sdPtr->isGles && glEndScope.valid && sdPtr->hasExtSemaphores && !sdPtr->fullEyeMode;
    uint32_t ringSlot = static_cast<uint32_t>(sdPtr->frameRingCounter++ & (kFrameRing - 1u));
    bool flushedGlesApp = false;
    GlesDirectStateGuard glDirectGuard(*sdPtr);
    VkDirectStereoBatch vkStereoBatch(*sdPtr, ringSlot);

    const XrCompositionLayerBaseHeader* modLayers[kMaxEndLayers] = {};
    XrCompositionLayerProjection modProjections[kMaxEndLayers] = {};
    XrCompositionLayerProjectionView modViews[kMaxEndLayers][kMaxProjViews] = {};
    SwapchainData* acquiredSc[kMaxSwapchains] = {};
    uint32_t acquiredCount = 0;

    double packMs = 0.0, cdspMs = 0.0, unpackMs = 0.0;
    uint64_t npuEyes = 0, fbEyes = 0;
    uint32_t layerCount = frameEndInfo ? minI32(static_cast<int32_t>(frameEndInfo->layerCount), kMaxEndLayers) : 0;
    bool updatedGazeThisFrame = false;

    if (frameEndInfo && layerCount > 0 && frameEndInfo->layers) {
        for (uint32_t li = 0; li < layerCount; li++) {
            const XrCompositionLayerBaseHeader* hdr = frameEndInfo->layers[li];
            if (!hdr || hdr->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                // Non-projection layers (e.g. XrCompositionLayerQuad UI menus) keep their real appSwapchain handle!
                modLayers[li] = hdr;
                continue;
            }
            const auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(hdr);
            uint32_t vCount = static_cast<uint32_t>(minI32(static_cast<int32_t>(proj->viewCount), kMaxProjViews));
            bool anyUpscaled = false;

            XrQuaternionf qHead = (vCount >= 2)
                ? computeCyclopeanQuat(proj->views[0].pose.orientation, proj->views[1].pose.orientation)
                : XrQuaternionf{0.0f, 0.0f, 0.0f, 1.0f};

            float viewR[kMaxProjViews][9] = {};
            for (uint32_t vi = 0; vi < vCount; vi++) {
                if (vCount >= 2) {
                    computeEyeToHeadMat(qHead, proj->views[vi].pose.orientation, viewR[vi]);
                } else {
                    viewR[vi][0] = 1.0f; viewR[vi][4] = 1.0f; viewR[vi][8] = 1.0f;
                }
            }

            if (!updatedGazeThisFrame && vCount >= 2) {
                updatedGazeThisFrame = true;
                syncProjectionFrameMetadata(*sdPtr, frameEndInfo, false);
                updateSessionEyeGaze(id, session, *sdPtr);
            } else if (!updatedGazeThisFrame) {
                sdPtr->gaze.resetToCenter();
            }

            for (uint32_t vi = 0; vi < vCount; vi++) {
                modViews[li][vi] = proj->views[vi];
                SwapchainData* scPtr = nullptr;
                {
                    SpinGuard lk;
                    scPtr = findSwapchain(modViews[li][vi].subImage.swapchain);
                    if (scPtr && !scPtr->upscaled) scPtr = nullptr;
                }
                if (!scPtr) continue;
                anyUpscaled = true;

                if (!useDirectGles && sdPtr->isGles && glEndScope.valid && !flushedGlesApp) {
                    if (!asyncSem) {
                        sdPtr->gl.Finish();
                    }
                    flushedGlesApp = true;
                }

                // Acquire/wait each unique compSwapchain ONCE per xrEndFrame (supports arraySize=2 multiview & side-by-side!)
                if (!scPtr->frameAcquired) {
                    XrSwapchainImageAcquireInfo acqInfo = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO, nullptr};
                    XrSwapchainImageWaitInfo waitInfo = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO, nullptr, XR_INFINITE_DURATION};
                    uint32_t compIdx = 0;
                    id.nextAcquireSwapchainImage(scPtr->compSwapchain, &acqInfo, &compIdx);
                    id.nextWaitSwapchainImage(scPtr->compSwapchain, &waitInfo);
                    scPtr->activeCompIdx = compIdx;
                    scPtr->frameAcquired = true;
                    acquiredSc[acquiredCount++] = scPtr;
                }

                // Detect whether multiple views in this projection share the same (swapchain, imageArrayIndex) (side-by-side atlas)
                bool sharedAtlasLayer = false;
                bool priorViewUsedSameLayer = false;
                for (uint32_t vj = 0; vj < vCount; vj++) {
                    if (vj == vi) continue;
                    if (proj->views[vj].subImage.swapchain == proj->views[vi].subImage.swapchain &&
                        proj->views[vj].subImage.imageArrayIndex == proj->views[vi].subImage.imageArrayIndex) {
                        sharedAtlasLayer = true;
                        if (vj < vi) priorViewUsedSameLayer = true;
                    }
                }

                XrRect2Di srcRect = modViews[li][vi].subImage.imageRect;
                if (srcRect.offset.x < 0) srcRect.offset.x = 0;
                if (srcRect.offset.y < 0) srcRect.offset.y = 0;
                if (srcRect.extent.width <= 0 || srcRect.offset.x + srcRect.extent.width > static_cast<int32_t>(scPtr->lowW)) {
                    srcRect.extent.width = static_cast<int32_t>(scPtr->lowW) - srcRect.offset.x;
                }
                if (srcRect.extent.height <= 0 || srcRect.offset.y + srcRect.extent.height > static_cast<int32_t>(scPtr->lowH)) {
                    srcRect.extent.height = static_cast<int32_t>(scPtr->lowH) - srcRect.offset.y;
                }

                XrRect2Di dstRect = {{0, 0}, {static_cast<int32_t>(scPtr->outW), static_cast<int32_t>(scPtr->outH)}};
                if (sharedAtlasLayer && scPtr->lowW > 0 && scPtr->lowH > 0) {
                    int32_t dx = static_cast<int32_t>((static_cast<int64_t>(srcRect.offset.x) * scPtr->outW + scPtr->lowW / 2) / scPtr->lowW);
                    int32_t dy = static_cast<int32_t>((static_cast<int64_t>(srcRect.offset.y) * scPtr->outH + scPtr->lowH / 2) / scPtr->lowH);
                    int32_t dw = static_cast<int32_t>((static_cast<int64_t>(srcRect.extent.width)  * scPtr->outW + scPtr->lowW / 2) / scPtr->lowW);
                    int32_t dh = static_cast<int32_t>((static_cast<int64_t>(srcRect.extent.height) * scPtr->outH + scPtr->lowH / 2) / scPtr->lowH);
                    if (dx + dw > static_cast<int32_t>(scPtr->outW)) dw = static_cast<int32_t>(scPtr->outW) - dx;
                    if (dy + dh > static_cast<int32_t>(scPtr->outH)) dh = static_cast<int32_t>(scPtr->outH) - dy;
                    dstRect = {{dx, dy}, {dw, dh}};
                }

                float gazeX = (vi < 2u) ? sdPtr->gaze.curHeadTanX[vi] : sdPtr->gaze.filtCycHeadTanX;
                float gazeY = (vi < 2u) ? sdPtr->gaze.curHeadTanY[vi] : sdPtr->gaze.filtCycHeadTanY;

                bool usedNpu = false;
                if (useDirectGles) {
                    glDirectGuard.begin();
                    upscaleOneEyeGlesDirect(*sdPtr, *scPtr, modViews[li][vi].subImage.imageArrayIndex, effDispMode,
                                            srcRect, dstRect, gazeX, gazeY, sdPtr->gaze.active,
                                            modViews[li][vi].fov, viewR[vi], unpackMs);
                } else if (allowDirectVk && scPtr->gfxPipeline != VK_NULL_HANDLE) {
                    sdPtr->lastUsedVkDirect = true;
                    VkCommandBuffer cb = vkStereoBatch.begin();
                    recordOneEyeVulkanDirect(cb, *sdPtr, *scPtr, modViews[li][vi].subImage.imageArrayIndex,
                                             effDispMode, srcRect, dstRect, priorViewUsedSameLayer,
                                             gazeX, gazeY, sdPtr->gaze.active,
                                             modViews[li][vi].fov, viewR[vi]);
                } else if (sdPtr->pipeUnpack != VK_NULL_HANDLE) {
                    upscaleOneEyeView(*sdPtr, *scPtr, modViews[li][vi].subImage.imageArrayIndex, ringSlot, asyncSem,
                                      gazeX, gazeY, modViews[li][vi].fov, viewR[vi],
                                      packMs, cdspMs, unpackMs, usedNpu);
                } else {
                    modViews[li][vi].subImage.swapchain = scPtr->appHandle;
                    modViews[li][vi].subImage.imageRect = srcRect;
                    continue;
                }
                if (usedNpu) npuEyes++; else fbEyes++;

                modViews[li][vi].subImage.swapchain = scPtr->compSwapchain;
                modViews[li][vi].subImage.imageRect = dstRect;
            }

            if (anyUpscaled) {
                modProjections[li] = *proj;
                modProjections[li].viewCount = vCount;
                modProjections[li].views = modViews[li];
                modLayers[li] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&modProjections[li]);
            } else {
                modLayers[li] = hdr;
            }
        }
    }

    if (vkStereoBatch.active) {
        unpackMs += vkStereoBatch.finishAndSubmit();
    }

    if (useDirectGles) {
        glDirectGuard.end();
        if (glEndScope.switched) {
            sdPtr->gl.Flush();
        }
    } else if (flushedGlesApp && sdPtr->isGles && glEndScope.valid) {
        if (asyncSem) {
            sdPtr->gl.Flush();
        } else {
            sdPtr->gl.Finish();
        }
    }

    for (uint32_t i = 0; i < acquiredCount; i++) {
        XrSwapchainImageReleaseInfo relInfo = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO, nullptr};
        id.nextReleaseSwapchainImage(acquiredSc[i]->compSwapchain, &relInfo);
        acquiredSc[i]->frameAcquired = false;
    }

    XrFrameEndInfo modEnd = *frameEndInfo;
    if (layerCount > 0) {
        modEnd.layerCount = layerCount;
        modEnd.layers = modLayers;
    }
    XrResult res = id.nextEndFrame(session, &modEnd);
    double tNow = nowMs();
    double totalMs = tNow - tFrame0;

    SfVrLayerStats snap = {};
    {
        SpinGuard lk;
        gStats.frames++;
        gStats.npu_eyes += npuEyes;
        gStats.fallback_eyes += fbEyes;
        gStats.last_pack_ms = packMs;
        gStats.last_cdsp_ms = cdspMs;
        gStats.last_unpack_ms = unpackMs;
        gStats.last_endframe_ms = totalMs;
        snap = gStats;
    }
    flushTelemetry(*sdPtr, tNow, snap);
    return res;
}

static XrResult XRAPI_CALL layer_xrDestroyInstance(XrInstance instance) {
    PFN_xrDestroyInstance nextFn = nullptr;
    {
        SpinGuard lk;
        InstanceData* id = findInstance(instance);
        if (!id) return XR_ERROR_HANDLE_INVALID;
        nextFn = id->nextDestroyInstance;
#ifndef SF_ANDROID_BIONIC
        publishOxrSharedGazeLocked(*id, nullptr, 0u);
#endif
        *id = InstanceData{};
    }
    return nextFn ? nextFn(instance) : XR_SUCCESS;
}

static XrResult XRAPI_CALL layer_xrGetInstanceProcAddr(
    XrInstance instance, const char* name, PFN_xrVoidFunction* function
) {
    if (!name || !function) return XR_ERROR_VALIDATION_FAILURE;
    *function = nullptr;

    if (strcmp(name, "xrGetInstanceProcAddr") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(layer_xrGetInstanceProcAddr);
        return XR_SUCCESS;
    }
    if (strcmp(name, "xrDestroyInstance") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(layer_xrDestroyInstance);
        return XR_SUCCESS;
    }

    PFN_xrGetInstanceProcAddr nextGipa = nullptr;
    bool isActive = false;
    {
        SpinGuard lk;
        InstanceData* id = findInstance(instance);
        if (id) {
            nextGipa = id->nextGetProcAddr;
            isActive = id->active;
        }
    }
    if (!isActive) {
        return nextGipa ? nextGipa(instance, name, function) : XR_ERROR_FUNCTION_UNSUPPORTED;
    }

    #define HANDLE_HOOK(fnName) \
        if (strcmp(name, #fnName) == 0) { \
            *function = reinterpret_cast<PFN_xrVoidFunction>(layer_##fnName); \
            return XR_SUCCESS; \
        }

    HANDLE_HOOK(xrEnumerateViewConfigurationViews)
    HANDLE_HOOK(xrGetVulkanInstanceExtensionsKHR)
    HANDLE_HOOK(xrCreateVulkanInstanceKHR)
    HANDLE_HOOK(xrGetVulkanDeviceExtensionsKHR)
    HANDLE_HOOK(xrCreateVulkanDeviceKHR)
    HANDLE_HOOK(xrCreateSession)
    HANDLE_HOOK(xrDestroySession)
    HANDLE_HOOK(xrCreateSwapchain)
    HANDLE_HOOK(xrDestroySwapchain)
    HANDLE_HOOK(xrEnumerateSwapchainImages)
    HANDLE_HOOK(xrAcquireSwapchainImage)
    HANDLE_HOOK(xrWaitSwapchainImage)
    HANDLE_HOOK(xrReleaseSwapchainImage)
    HANDLE_HOOK(xrEndFrame)
    #undef HANDLE_HOOK

    return nextGipa ? nextGipa(instance, name, function) : XR_ERROR_FUNCTION_UNSUPPORTED;
}

static XrResult XRAPI_CALL layer_xrCreateApiLayerInstance(
    const XrInstanceCreateInfo* info, const XrApiLayerCreateInfo* apiLayerInfo, XrInstance* instance
) {
#ifndef SF_ANDROID_BIONIC
    initOxrSharedGazeEnv();
#endif
    if (!info || !apiLayerInfo || !apiLayerInfo->nextInfo ||
        apiLayerInfo->nextInfo->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO) {
        return XR_ERROR_VALIDATION_FAILURE;
    }
    XrApiLayerCreateInfo nextLayerInfo = *apiLayerInfo;
    nextLayerInfo.nextInfo = apiLayerInfo->nextInfo->next;

    PFN_xrGetInstanceProcAddr nextGipa = apiLayerInfo->nextInfo->nextGetInstanceProcAddr;
    PFN_xrCreateApiLayerInstance nextCreate = apiLayerInfo->nextInfo->nextCreateApiLayerInstance;

    const char* disNew = getenv(kSfEnvDisableOpenXr);
    const char* disLeg = getenv(kSfEnvLegacyDisable);
    const char* enNew  = getenv(kSfEnvEnableOpenXr);
    const char* enLeg  = getenv(kSfEnvLegacyEnable);
    bool isDisabled = (disNew && strcmp(disNew, "1") == 0) || (disLeg && strcmp(disLeg, "1") == 0);
    bool isEnabled  = (enNew  && strcmp(enNew,  "1") == 0) || (enLeg  && strcmp(enLeg,  "1") == 0);
#ifdef SF_ANDROID_BIONIC
    bool active = !isDisabled && isEnabled;
#else
    bool active = !isDisabled;
    (void)isEnabled;
    if (active) {
        const char* keepRpo = getenv("SF_VR_KEEP_VALVE_RPO");
        const char* wrapRpo = getenv("STEAM_LAUNCH_WRAPPER_RPO");
        const bool stripRpo = !((keepRpo && strcmp(keepRpo, "1") == 0) ||
                                (wrapRpo && strcmp(wrapRpo, "1") == 0));
        const char* disFdm  = getenv("DISABLE_VULKAN_FDM_INJECTION_LAYER");
        const char* wrapFdm = getenv("STEAM_LAUNCH_WRAPPER_FDM");
        const bool stripFdm = (disFdm && strcmp(disFdm, "1") == 0) &&
                              !(wrapFdm && strcmp(wrapFdm, "1") == 0);
        if (stripRpo || stripFdm) {
            const char* vkLayers = getenv("VK_INSTANCE_LAYERS");
            if (vkLayers && vkLayers[0] != '\0') {
                char cleaned[2048] = {};
                size_t outLen = 0;
                bool removedAny = false;
                bool overflow = false;
                const char* p = vkLayers;
                while (*p) {
                    while (*p == ':' || *p == ';' || *p == ' ' || *p == '\t') ++p;
                    if (!*p) break;
                    const char* start = p;
                    while (*p && *p != ':' && *p != ';') ++p;
                    size_t tokLen = static_cast<size_t>(p - start);
                    while (tokLen > 0 && (start[tokLen - 1] == ' ' || start[tokLen - 1] == '\t')) --tokLen;
                    if (tokLen == 0) continue;
                    if ((stripRpo && tokLen == 18u && strncmp(start, "VK_LAYER_VALVE_rpo", 18u) == 0) ||
                        (stripFdm && tokLen == 28u && strncmp(start, "VK_LAYER_VALVE_fdm_injection", 28u) == 0)) {
                        removedAny = true;
                    } else {
                        size_t need = (outLen > 0 ? 1u : 0u) + tokLen;
                        if (outLen + need >= sizeof(cleaned)) {
                            overflow = true;
                            break;
                        }
                        if (outLen > 0) cleaned[outLen++] = ':';
                        memcpy(cleaned + outLen, start, tokLen);
                        outLen += tokLen;
                    }
                }
                if (removedAny && !overflow) {
                    cleaned[outLen] = '\0';
                    if (outLen == 0) {
                        unsetenv("VK_INSTANCE_LAYERS");
                    } else {
                        setenv("VK_INSTANCE_LAYERS", cleaned, 1);
                    }
                }
            }
        }
    }
#endif

    // Append XR_FB_swapchain_update_state + XR_FB_foveation + XR_META_foveation_eye_tracked when active
    // so SteamVR vrclient.so (which requires XR_FB_swapchain_update_state whenever XR_FB_foveation is enabled!)
    // exposes live stereo eye gaze via xrGetFoveationEyeTrackedStateMETA without triggering a double nextCreate
    // fallback in wineopenxr, and automatically heals titles (e.g. Hellsweeper VR) that omit XR_FB_swapchain_update_state.
    bool enabledEyeExt = false;
    XrResult res = XR_ERROR_INITIALIZATION_FAILED;
    if (active && info->enabledExtensionCount < 120u) {
        const char* extBuf[128] = {};
        uint32_t extCnt = 0;
        bool hasFbSwapUpdate = false, hasFbFov = false, hasMetaEye = false;
        for (uint32_t i = 0; i < info->enabledExtensionCount; i++) {
            const char* e = info->enabledExtensionNames ? info->enabledExtensionNames[i] : nullptr;
            if (!e) continue;
            extBuf[extCnt++] = e;
            if (strcmp(e, "XR_FB_swapchain_update_state") == 0)  hasFbSwapUpdate = true;
            if (strcmp(e, "XR_FB_foveation") == 0)               hasFbFov = true;
            if (strcmp(e, "XR_META_foveation_eye_tracked") == 0) hasMetaEye = true;
        }
        if (!hasFbSwapUpdate) extBuf[extCnt++] = "XR_FB_swapchain_update_state";
        if (!hasFbFov)        extBuf[extCnt++] = "XR_FB_foveation";
        if (!hasMetaEye)      extBuf[extCnt++] = "XR_META_foveation_eye_tracked";
        XrInstanceCreateInfo modInfo = *info;
        modInfo.enabledExtensionCount = extCnt;
        modInfo.enabledExtensionNames = extBuf;
        res = nextCreate(&modInfo, &nextLayerInfo, instance);
        if (res == XR_SUCCESS) {
            enabledEyeExt = true;
        } else if (hasFbFov && !hasFbSwapUpdate) {
            // App requested XR_FB_foveation without XR_FB_swapchain_update_state on a runtime without META eye tracking
            const char* fixBuf[128] = {};
            uint32_t fixCnt = 0;
            for (uint32_t i = 0; i < info->enabledExtensionCount; i++) {
                const char* e = info->enabledExtensionNames ? info->enabledExtensionNames[i] : nullptr;
                if (e) fixBuf[fixCnt++] = e;
            }
            fixBuf[fixCnt++] = "XR_FB_swapchain_update_state";
            XrInstanceCreateInfo fixInfo = *info;
            fixInfo.enabledExtensionCount = fixCnt;
            fixInfo.enabledExtensionNames = fixBuf;
            res = nextCreate(&fixInfo, &nextLayerInfo, instance);
            if (res != XR_SUCCESS) res = nextCreate(info, &nextLayerInfo, instance);
        } else {
            // Non-SteamVR / unit-test runtime without XR_META_foveation_eye_tracked: retry cleanly unmodified!
            res = nextCreate(info, &nextLayerInfo, instance);
        }
    } else {
        res = nextCreate(info, &nextLayerInfo, instance);
    }
    if (res != XR_SUCCESS) return res;

    InstanceData id = {};
    id.used = true;
    id.active = active;
    id.hasMetaEyeTrackedFov = enabledEyeExt;
    if (active) {
        readConfiguredRenderTarget(id.renderScale, id.renderPx);
        id.targetCached = true;
    } else {
        id.renderScale = 1.0f;
    }
    id.instance = *instance;
    id.nextGetProcAddr = nextGipa;
    nextGipa(*instance, "xrDestroyInstance", reinterpret_cast<PFN_xrVoidFunction*>(&id.nextDestroyInstance));
    if (active) {
        nextGipa(*instance, "xrEnumerateViewConfigurationViews", reinterpret_cast<PFN_xrVoidFunction*>(&id.nextEnumViews));
        nextGipa(*instance, "xrGetVulkanInstanceExtensionsKHR", reinterpret_cast<PFN_xrVoidFunction*>(&id.nextGetVkInstExts));
        nextGipa(*instance, "xrCreateVulkanInstanceKHR", reinterpret_cast<PFN_xrVoidFunction*>(&id.nextCreateVkInst));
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
        nextGipa(*instance, "xrGetFoveationEyeTrackedStateMETA",
                 reinterpret_cast<PFN_xrVoidFunction*>(&id.nextGetFoveationEyeTrackedState));
    }

    SpinGuard lk;
    for (uint32_t i = 0; i < kMaxInstances; i++) {
        if (!gInstances[i].used) {
            gInstances[i] = id;
            break;
        }
    }
    SF_LOGI("OpenXR API layer (%s) attached to instance %p (active=%d, eyeTrackExt=%d, app=%s)",
            SF_VR_BUILD_VERSION, *instance, active ? 1 : 0, id.nextGetFoveationEyeTrackedState ? 1 : 0,
            info->applicationInfo.applicationName);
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
    XrVersion targetVer = XR_MAKE_VERSION(1, 1, 0);
    if (targetVer > loaderInfo->maxApiVersion) targetVer = loaderInfo->maxApiVersion;
    if (targetVer < loaderInfo->minApiVersion) targetVer = loaderInfo->minApiVersion;
    apiLayerRequest->layerInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
    apiLayerRequest->layerApiVersion = targetVer;
    apiLayerRequest->getInstanceProcAddr = layer_xrGetInstanceProcAddr;
    apiLayerRequest->createApiLayerInstance = layer_xrCreateApiLayerInstance;
    return XR_SUCCESS;
}

__attribute__((visibility("default")))
void sf_vr_layer_get_stats(SfVrLayerStats* outStats, int reset) {
    SpinGuard lk;
    if (outStats) *outStats = gStats;
    if (reset) gStats = {};
}

__attribute__((visibility("default")))
double sf_vr_layer_get_last_gpu_ms(void) {
    SpinGuard lk;
    for (uint32_t i = 0; i < kMaxSessions; i++) {
        if (gSessions[i].used && gSessions[i].lastGpuUpscaleMs > 0.0) {
            return gSessions[i].lastGpuUpscaleMs;
        }
    }
    return 0.0;
}

} // extern "C"
