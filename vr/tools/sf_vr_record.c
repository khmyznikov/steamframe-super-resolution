// sf_vr_record.c — Zero-overhead Steam Frame VR mirror recorder.
//
// Architecture:
//   1. Pins all recorder threads strictly to Cortex-A520 Little Cores (CPU 0-1) so VR game
//      threads and vrcompositor on Performance/Prime cores (CPU 2-7) suffer zero preemption.
//   2. Acquires SteamVR's "system.HeadsetView" overlay directly as a native Vulkan VkImage via
//      IVROverlayView_003::AcquireOverlayView (DeviceType_Vulkan = 1, bypassing OpenGL/Zink,
//      v4l2cam, and v4l2loopback completely; optional --backend v4l2 fallback also supported).
//   3. Copies asynchronously into a 3-slot triple-buffered HOST_VISIBLE | HOST_CACHED VkBuffer
//      ring on Turnip so neither vrcompositor nor sf_vr_record ever stalls on a GPU readback.
//   4. Converts completed slot (N-2) RGBA8/BGRA8 -> BT.709 NV12 using ARMv8 NEON SIMD directly
//      into Qualcomm Iris (/dev/video-enc0) MMAP V4L2 OUTPUT buffers and encodes in fixed-function
//      H.264 High / HEVC Main silicon (0% Adreno 3D shader load, >800 FPS @ 1080p capacity).
//   5. Emits a microsecond-timestamped IVF stream (1,000,000 Hz CLOCK_MONOTONIC timebase) for
//      instant zero-transcode (-c copy) MP4 remuxing with PipeWire game audio.

#define _GNU_SOURCE
#define VK_NO_PROTOTYPES

#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#ifndef V4L2_CID_MPEG_VIDEO_PREPEND_SPSPPS_TO_IDR
#define V4L2_CID_MPEG_VIDEO_PREPEND_SPSPPS_TO_IDR (V4L2_CID_CODEC_BASE + 644)
#endif

static bool is_parameter_set_only_au(const uint8_t* data, uint32_t len, bool hevc) {
    if (len == 0 || len > 1024) return false;
    bool saw_nal = false;
    for (uint32_t i = 0; i + 4 < len; i++) {
        uint32_t sc = 0;
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) sc = 3;
        else if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 && data[i + 3] == 1) sc = 4;
        if (!sc || i + sc >= len) continue;
        saw_nal = true;
        uint8_t h = data[i + sc];
        if (!hevc) {
            uint8_t nt = h & 0x1fu;
            if (nt >= 1u && nt <= 5u) return false;  // VCL slice present
        } else {
            uint8_t nt = (h >> 1) & 0x3fu;
            if (nt <= 31u) return false;             // HEVC VCL slice present
        }
        i += sc;
    }
    return saw_nal;
}

static volatile sig_atomic_t g_stop = 0;
static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static uint64_t mono_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void sleep_until_ns(uint64_t target_ns) {
    struct timespec ts;
    ts.tv_sec = (time_t)(target_ns / 1000000000ULL);
    ts.tv_nsec = (long)(target_ns % 1000000000ULL);
    while (!g_stop && clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {
    }
}

static void pin_little_cores(void) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(0, &set);
    CPU_SET(1, &set);
    (void)sched_setaffinity(0, sizeof(set), &set);
}

static bool poll_stdin_quit(void) {
    struct pollfd pfd = {STDIN_FILENO, POLLIN, 0};
    if (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
        char buf[16];
        ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] == 'q' || buf[i] == 'Q') return true;
        }
    }
    return false;
}

// -----------------------------------------------------------------------------
// BT.709 Studio-Range Color Conversion (ARMv8 NEON + portable C tail/fallback)
// -----------------------------------------------------------------------------

static inline uint8_t clamp_u8(int v) {
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static void rgba_to_nv12_bt709(const uint8_t* __restrict src, int src_pitch, int w, int h,
                               bool is_bgra, bool vflip,
                               uint8_t* __restrict dst_y, uint8_t* __restrict dst_uv, int dst_stride) {
#if defined(__aarch64__)
    const uint8x8_t cy_r = vdup_n_u8(47);   // 0.1826 * 256
    const uint8x8_t cy_g = vdup_n_u8(157);  // 0.6142 * 256
    const uint8x8_t cy_b = vdup_n_u8(16);   // 0.0620 * 256
    const int16x8_t cu_r = vdupq_n_s16(-26);
    const int16x8_t cu_g = vdupq_n_s16(-87);
    const int16x8_t cu_b = vdupq_n_s16(112);
    const int16x8_t cv_r = vdupq_n_s16(112);
    const int16x8_t cv_g = vdupq_n_s16(-102);
    const int16x8_t cv_b = vdupq_n_s16(-10);
    const uint16x8_t y_off = vdupq_n_u16(16 * 256 + 128);
    const int16x8_t uv_off = vdupq_n_s16(128);
#endif

    const int ri = is_bgra ? 2 : 0;
    const int bi = is_bgra ? 0 : 2;

    int row = 0;
    for (; row + 1 < h; row += 2) {
        int srow0 = vflip ? (h - 1 - row)       : row;
        int srow1 = vflip ? (h - 1 - (row + 1)) : (row + 1);
        const uint8_t* s0 = src + (size_t)srow0 * (size_t)src_pitch;
        const uint8_t* s1 = src + (size_t)srow1 * (size_t)src_pitch;
        uint8_t* dy0 = dst_y + (size_t)row * (size_t)dst_stride;
        uint8_t* dy1 = dy0 + (size_t)dst_stride;
        uint8_t* duv = dst_uv + (size_t)(row >> 1) * (size_t)dst_stride;

        int x = 0;
#if defined(__aarch64__)
        for (; x + 16 <= w; x += 16) {
            uint8x16x4_t p0 = vld4q_u8(s0 + (size_t)x * 4);
            uint8x16x4_t p1 = vld4q_u8(s1 + (size_t)x * 4);
            uint8x16_t r0 = is_bgra ? p0.val[2] : p0.val[0];
            uint8x16_t g0 = p0.val[1];
            uint8x16_t b0 = is_bgra ? p0.val[0] : p0.val[2];
            uint8x16_t r1 = is_bgra ? p1.val[2] : p1.val[0];
            uint8x16_t g1 = p1.val[1];
            uint8x16_t b1 = is_bgra ? p1.val[0] : p1.val[2];

            uint16x8_t y0_lo = y_off;
            y0_lo = vmlal_u8(y0_lo, vget_low_u8(r0), cy_r);
            y0_lo = vmlal_u8(y0_lo, vget_low_u8(g0), cy_g);
            y0_lo = vmlal_u8(y0_lo, vget_low_u8(b0), cy_b);
            uint16x8_t y0_hi = y_off;
            y0_hi = vmlal_u8(y0_hi, vget_high_u8(r0), cy_r);
            y0_hi = vmlal_u8(y0_hi, vget_high_u8(g0), cy_g);
            y0_hi = vmlal_u8(y0_hi, vget_high_u8(b0), cy_b);
            vst1q_u8(dy0 + x, vcombine_u8(vshrn_n_u16(y0_lo, 8), vshrn_n_u16(y0_hi, 8)));

            uint16x8_t y1_lo = y_off;
            y1_lo = vmlal_u8(y1_lo, vget_low_u8(r1), cy_r);
            y1_lo = vmlal_u8(y1_lo, vget_low_u8(g1), cy_g);
            y1_lo = vmlal_u8(y1_lo, vget_low_u8(b1), cy_b);
            uint16x8_t y1_hi = y_off;
            y1_hi = vmlal_u8(y1_hi, vget_high_u8(r1), cy_r);
            y1_hi = vmlal_u8(y1_hi, vget_high_u8(g1), cy_g);
            y1_hi = vmlal_u8(y1_hi, vget_high_u8(b1), cy_b);
            vst1q_u8(dy1 + x, vcombine_u8(vshrn_n_u16(y1_lo, 8), vshrn_n_u16(y1_hi, 8)));

            uint16x8_t r_avg = vrhaddq_u16(vpaddlq_u8(r0), vpaddlq_u8(r1));
            uint16x8_t g_avg = vrhaddq_u16(vpaddlq_u8(g0), vpaddlq_u8(g1));
            uint16x8_t b_avg = vrhaddq_u16(vpaddlq_u8(b0), vpaddlq_u8(b1));
            int16x8_t r8 = vreinterpretq_s16_u16(vshrq_n_u16(r_avg, 1));
            int16x8_t g8 = vreinterpretq_s16_u16(vshrq_n_u16(g_avg, 1));
            int16x8_t b8 = vreinterpretq_s16_u16(vshrq_n_u16(b_avg, 1));

            int16x8_t u = vaddq_s16(uv_off, vshrq_n_s16(
                vaddq_s16(vaddq_s16(vmulq_s16(r8, cu_r), vmulq_s16(g8, cu_g)), vmulq_s16(b8, cu_b)), 8));
            int16x8_t v = vaddq_s16(uv_off, vshrq_n_s16(
                vaddq_s16(vaddq_s16(vmulq_s16(r8, cv_r), vmulq_s16(g8, cv_g)), vmulq_s16(b8, cv_b)), 8));
            uint8x8x2_t uv_z;
            uv_z.val[0] = vqmovun_s16(u);
            uv_z.val[1] = vqmovun_s16(v);
            vst2_u8(duv + x, uv_z);
        }
#endif
        for (; x + 1 < w; x += 2) {
            const uint8_t* p00 = s0 + (size_t)x * 4;
            const uint8_t* p01 = p00 + 4;
            const uint8_t* p10 = s1 + (size_t)x * 4;
            const uint8_t* p11 = p10 + 4;
            dy0[x]     = clamp_u8(((47 * p00[ri] + 157 * p00[1] + 16 * p00[bi] + 128) >> 8) + 16);
            dy0[x + 1] = clamp_u8(((47 * p01[ri] + 157 * p01[1] + 16 * p01[bi] + 128) >> 8) + 16);
            dy1[x]     = clamp_u8(((47 * p10[ri] + 157 * p10[1] + 16 * p10[bi] + 128) >> 8) + 16);
            dy1[x + 1] = clamp_u8(((47 * p11[ri] + 157 * p11[1] + 16 * p11[bi] + 128) >> 8) + 16);
            int r = (p00[ri] + p01[ri] + p10[ri] + p11[ri] + 2) >> 2;
            int g = (p00[1]  + p01[1]  + p10[1]  + p11[1]  + 2) >> 2;
            int b = (p00[bi] + p01[bi] + p10[bi] + p11[bi] + 2) >> 2;
            duv[x]     = clamp_u8(((-26 * r - 87 * g + 112 * b + 128) >> 8) + 128);
            duv[x + 1] = clamp_u8(((112 * r - 102 * g - 10 * b + 128) >> 8) + 128);
        }
    }

    if (row < h) {
        int srow0 = vflip ? (h - 1 - row) : row;
        const uint8_t* s0 = src + (size_t)srow0 * (size_t)src_pitch;
        uint8_t* dy = dst_y + (size_t)row * (size_t)dst_stride;
        uint8_t* duv = dst_uv + (size_t)(row >> 1) * (size_t)dst_stride;
        for (int x = 0; x + 1 < w; x += 2) {
            const uint8_t* p00 = s0 + (size_t)x * 4;
            const uint8_t* p01 = p00 + 4;
            dy[x]     = clamp_u8(((47 * p00[ri] + 157 * p00[1] + 16 * p00[bi] + 128) >> 8) + 16);
            dy[x + 1] = clamp_u8(((47 * p01[ri] + 157 * p01[1] + 16 * p01[bi] + 128) >> 8) + 16);
            int r = (p00[ri] + p01[ri] + 1) >> 1;
            int g = (p00[1]  + p01[1]  + 1) >> 1;
            int b = (p00[bi] + p01[bi] + 1) >> 1;
            duv[x]     = clamp_u8(((-26 * r - 87 * g + 112 * b + 128) >> 8) + 128);
            duv[x + 1] = clamp_u8(((112 * r - 102 * g - 10 * b + 128) >> 8) + 128);
        }
    }
}

static void rgb24_to_nv12_bt709(const uint8_t* __restrict rgb, int w, int h,
                                uint8_t* __restrict dst_y, uint8_t* __restrict dst_uv, int dst_stride) {
#if defined(__aarch64__)
    const uint8x8_t cy_r = vdup_n_u8(47);
    const uint8x8_t cy_g = vdup_n_u8(157);
    const uint8x8_t cy_b = vdup_n_u8(16);
    const int16x8_t cu_r = vdupq_n_s16(-26);
    const int16x8_t cu_g = vdupq_n_s16(-87);
    const int16x8_t cu_b = vdupq_n_s16(112);
    const int16x8_t cv_r = vdupq_n_s16(112);
    const int16x8_t cv_g = vdupq_n_s16(-102);
    const int16x8_t cv_b = vdupq_n_s16(-10);
    const uint16x8_t y_off = vdupq_n_u16(16 * 256 + 128);
    const int16x8_t uv_off = vdupq_n_s16(128);
#endif
    for (int row = 0; row < h; row++) {
        const uint8_t* s0 = rgb + (size_t)row * (size_t)w * 3;
        const uint8_t* s1 = rgb + (size_t)(row + 1 < h ? row + 1 : row) * (size_t)w * 3;
        uint8_t* dy = dst_y + (size_t)row * (size_t)dst_stride;
        uint8_t* duv = dst_uv + (size_t)(row >> 1) * (size_t)dst_stride;
        int x = 0;
#if defined(__aarch64__)
        for (; x + 16 <= w; x += 16) {
            uint8x16x3_t p0 = vld3q_u8(s0 + (size_t)x * 3);
            uint16x8_t y_lo = y_off;
            y_lo = vmlal_u8(y_lo, vget_low_u8(p0.val[0]), cy_r);
            y_lo = vmlal_u8(y_lo, vget_low_u8(p0.val[1]), cy_g);
            y_lo = vmlal_u8(y_lo, vget_low_u8(p0.val[2]), cy_b);
            uint16x8_t y_hi = y_off;
            y_hi = vmlal_u8(y_hi, vget_high_u8(p0.val[0]), cy_r);
            y_hi = vmlal_u8(y_hi, vget_high_u8(p0.val[1]), cy_g);
            y_hi = vmlal_u8(y_hi, vget_high_u8(p0.val[2]), cy_b);
            vst1q_u8(dy + x, vcombine_u8(vshrn_n_u16(y_lo, 8), vshrn_n_u16(y_hi, 8)));

            if ((row & 1) == 0) {
                uint8x16x3_t p1 = vld3q_u8(s1 + (size_t)x * 3);
                uint16x8_t r_avg = vrhaddq_u16(vpaddlq_u8(p0.val[0]), vpaddlq_u8(p1.val[0]));
                uint16x8_t g_avg = vrhaddq_u16(vpaddlq_u8(p0.val[1]), vpaddlq_u8(p1.val[1]));
                uint16x8_t b_avg = vrhaddq_u16(vpaddlq_u8(p0.val[2]), vpaddlq_u8(p1.val[2]));
                int16x8_t r8 = vreinterpretq_s16_u16(vshrq_n_u16(r_avg, 1));
                int16x8_t g8 = vreinterpretq_s16_u16(vshrq_n_u16(g_avg, 1));
                int16x8_t b8 = vreinterpretq_s16_u16(vshrq_n_u16(b_avg, 1));
                int16x8_t u = vaddq_s16(uv_off, vshrq_n_s16(
                    vaddq_s16(vaddq_s16(vmulq_s16(r8, cu_r), vmulq_s16(g8, cu_g)), vmulq_s16(b8, cu_b)), 8));
                int16x8_t v = vaddq_s16(uv_off, vshrq_n_s16(
                    vaddq_s16(vaddq_s16(vmulq_s16(r8, cv_r), vmulq_s16(g8, cv_g)), vmulq_s16(b8, cv_b)), 8));
                uint8x8x2_t uv_z;
                uv_z.val[0] = vqmovun_s16(u);
                uv_z.val[1] = vqmovun_s16(v);
                vst2_u8(duv + x, uv_z);
            }
        }
#endif
        for (; x + 1 < w; x += 2) {
            const uint8_t* p00 = s0 + (size_t)x * 3;
            const uint8_t* p01 = p00 + 3;
            dy[x]     = clamp_u8(((47 * p00[0] + 157 * p00[1] + 16 * p00[2] + 128) >> 8) + 16);
            dy[x + 1] = clamp_u8(((47 * p01[0] + 157 * p01[1] + 16 * p01[2] + 128) >> 8) + 16);
            if ((row & 1) == 0) {
                const uint8_t* p10 = s1 + (size_t)x * 3;
                const uint8_t* p11 = p10 + 3;
                int r = (p00[0] + p01[0] + p10[0] + p11[0] + 2) >> 2;
                int g = (p00[1] + p01[1] + p10[1] + p11[1] + 2) >> 2;
                int b = (p00[2] + p01[2] + p10[2] + p11[2] + 2) >> 2;
                duv[x]     = clamp_u8(((-26 * r - 87 * g + 112 * b + 128) >> 8) + 128);
                duv[x + 1] = clamp_u8(((112 * r - 102 * g - 10 * b + 128) >> 8) + 128);
            }
        }
    }
}

// -----------------------------------------------------------------------------
// IVF Microsecond VFR Container Writer (32B file header + 12B frame header)
// -----------------------------------------------------------------------------

typedef struct {
    FILE* fp;
    uint32_t frames;
    uint64_t bytes;
} IvfWriter;

static void write_le16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void write_le32(uint8_t* p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void write_le64(uint8_t* p, uint64_t v) {
    write_le32(p, (uint32_t)v);
    write_le32(p + 4, (uint32_t)(v >> 32));
}

static bool ivf_open(IvfWriter* w, const char* path, bool hevc, uint16_t width, uint16_t height) {
    memset(w, 0, sizeof(*w));
    w->fp = fopen(path, "wb");
    if (!w->fp) return false;
    uint8_t hdr[32] = {0};
    memcpy(hdr, "DKIF", 4);
    write_le16(hdr + 4, 0);
    write_le16(hdr + 6, 32);
    memcpy(hdr + 8, hevc ? "HEVC" : "H264", 4);
    write_le16(hdr + 12, width);
    write_le16(hdr + 14, height);
    write_le32(hdr + 16, 1000000u);  // 1 us timebase denominator
    write_le32(hdr + 20, 1u);        // 1 us timebase numerator
    write_le32(hdr + 24, 0u);        // patched on close
    write_le32(hdr + 28, 0u);
    return fwrite(hdr, 1, 32, w->fp) == 32;
}

static bool ivf_write_frame(IvfWriter* w, const uint8_t* data, uint32_t len, uint64_t pts_us) {
    uint8_t fhdr[12];
    write_le32(fhdr, len);
    write_le64(fhdr + 4, pts_us);
    if (fwrite(fhdr, 1, 12, w->fp) != 12) return false;
    if (len > 0 && fwrite(data, 1, len, w->fp) != len) return false;
    w->frames++;
    w->bytes += len;
    return true;
}

static void ivf_close(IvfWriter* w) {
    if (!w->fp) return;
    if (fseek(w->fp, 24, SEEK_SET) == 0) {
        uint8_t nf[4];
        write_le32(nf, w->frames);
        (void)fwrite(nf, 1, 4, w->fp);
    }
    fflush(w->fp);
    fclose(w->fp);
    w->fp = NULL;
}

// -----------------------------------------------------------------------------
// Qualcomm Iris V4L2 M2M Hardware Video Encoder (/dev/video-enc0)
// -----------------------------------------------------------------------------

#define IRIS_BUFS 6

typedef struct {
    void* ptr;
    size_t len;
} MmapBuf;

typedef struct {
    int fd;
    int width;
    int height;
    int stride;
    int aligned_h;
    bool hevc;
    MmapBuf out_bufs[IRIS_BUFS];
    MmapBuf cap_bufs[IRIS_BUFS];
    bool out_free[IRIS_BUFS];
    uint32_t out_count;
    uint32_t cap_count;
    uint8_t codec_cfg[4096];
    size_t codec_cfg_len;
    uint64_t first_pts_ns;
    bool have_first_pts;
} IrisEncoder;

static void set_v4l2_ctrl(int fd, uint32_t id, int32_t val) {
    struct v4l2_control c = {id, val};
    (void)ioctl(fd, VIDIOC_S_CTRL, &c);
}

static bool iris_init(IrisEncoder* e, const char* dev_path, int w, int h, int fps,
                      int bitrate_bps, bool hevc) {
    memset(e, 0, sizeof(*e));
    e->fd = open(dev_path, O_RDWR | O_NONBLOCK);
    if (e->fd < 0) {
        fprintf(stderr, "sf_vr_record: open(%s) failed: %s\n", dev_path, strerror(errno));
        return false;
    }
    e->width = w;
    e->height = h;
    e->hevc = hevc;

    // Encoder controls before format negotiation
    set_v4l2_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_B_FRAMES, 0);
    set_v4l2_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_GOP_SIZE, fps > 0 ? fps : 60);
    set_v4l2_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_BITRATE_MODE, V4L2_MPEG_VIDEO_BITRATE_MODE_VBR);
    set_v4l2_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_BITRATE, bitrate_bps);
    set_v4l2_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_BITRATE_PEAK,
                  bitrate_bps > 160000000 ? 240000000 : (bitrate_bps * 3) / 2);
    set_v4l2_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_HEADER_MODE,
                  V4L2_MPEG_VIDEO_HEADER_MODE_JOINED_WITH_1ST_FRAME);
    set_v4l2_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_PREPEND_SPSPPS_TO_IDR, 1);
    if (!hevc) {
        set_v4l2_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_H264_PROFILE, V4L2_MPEG_VIDEO_H264_PROFILE_HIGH);
        set_v4l2_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_H264_ENTROPY_MODE,
                      V4L2_MPEG_VIDEO_H264_ENTROPY_MODE_CABAC);
        set_v4l2_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_H264_LEVEL, V4L2_MPEG_VIDEO_H264_LEVEL_5_1);
    } else {
        set_v4l2_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_HEVC_PROFILE, V4L2_MPEG_VIDEO_HEVC_PROFILE_MAIN);
        set_v4l2_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_HEVC_LEVEL, V4L2_MPEG_VIDEO_HEVC_LEVEL_5_1);
    }

    // CAPTURE plane (compressed H.264 / HEVC bitstream)
    struct v4l2_format cfmt;
    memset(&cfmt, 0, sizeof(cfmt));
    cfmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    cfmt.fmt.pix_mp.width = (uint32_t)w;
    cfmt.fmt.pix_mp.height = (uint32_t)h;
    cfmt.fmt.pix_mp.pixelformat = hevc ? V4L2_PIX_FMT_HEVC : V4L2_PIX_FMT_H264;
    cfmt.fmt.pix_mp.num_planes = 1;
    cfmt.fmt.pix_mp.plane_fmt[0].sizeimage = 4 * 1024 * 1024;
    if (ioctl(e->fd, VIDIOC_S_FMT, &cfmt) < 0) {
        fprintf(stderr, "sf_vr_record: VIDIOC_S_FMT(CAPTURE) failed: %s\n", strerror(errno));
        return false;
    }

    // OUTPUT plane (1-plane contiguous NV12 with Qualcomm 64/128-aligned height)
    struct v4l2_format ofmt;
    memset(&ofmt, 0, sizeof(ofmt));
    ofmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    ofmt.fmt.pix_mp.width = (uint32_t)w;
    ofmt.fmt.pix_mp.height = (uint32_t)h;
    ofmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
    ofmt.fmt.pix_mp.colorspace = V4L2_COLORSPACE_REC709;
    ofmt.fmt.pix_mp.ycbcr_enc = V4L2_YCBCR_ENC_709;
    ofmt.fmt.pix_mp.quantization = V4L2_QUANTIZATION_LIM_RANGE;
    ofmt.fmt.pix_mp.xfer_func = V4L2_XFER_FUNC_709;
    ofmt.fmt.pix_mp.num_planes = 1;
    if (ioctl(e->fd, VIDIOC_S_FMT, &ofmt) < 0) {
        fprintf(stderr, "sf_vr_record: VIDIOC_S_FMT(OUTPUT) failed: %s\n", strerror(errno));
        return false;
    }
    e->stride = (int)ofmt.fmt.pix_mp.plane_fmt[0].bytesperline;
    uint32_t sizeimage = ofmt.fmt.pix_mp.plane_fmt[0].sizeimage;
    e->aligned_h = (int)((sizeimage * 2u) / (uint32_t)(e->stride * 3));
    if (e->aligned_h < h) e->aligned_h = (int)ofmt.fmt.pix_mp.height;

    struct v4l2_selection sel;
    memset(&sel, 0, sizeof(sel));
    sel.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
    sel.target = V4L2_SEL_TGT_CROP;
    sel.r.width = (uint32_t)w;
    sel.r.height = (uint32_t)h;
    (void)ioctl(e->fd, VIDIOC_S_SELECTION, &sel);

    struct v4l2_streamparm parm;
    memset(&parm, 0, sizeof(parm));
    parm.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    parm.parm.output.timeperframe.numerator = 1;
    parm.parm.output.timeperframe.denominator = (uint32_t)(fps > 0 ? fps : 60);
    (void)ioctl(e->fd, VIDIOC_S_PARM, &parm);

    // Re-apply bitrate after S_FMT/S_PARM in case driver recalculated defaults
    set_v4l2_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_BITRATE, bitrate_bps);
    set_v4l2_ctrl(e->fd, V4L2_CID_MPEG_VIDEO_BITRATE_PEAK,
                  bitrate_bps > 160000000 ? 240000000 : (bitrate_bps * 3) / 2);

    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = IRIS_BUFS;
    req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(e->fd, VIDIOC_REQBUFS, &req) < 0 || req.count < 2) return false;
    e->out_count = req.count < IRIS_BUFS ? req.count : IRIS_BUFS;
    for (uint32_t i = 0; i < e->out_count; i++) {
        struct v4l2_buffer b;
        struct v4l2_plane p;
        memset(&b, 0, sizeof(b));
        memset(&p, 0, sizeof(p));
        b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        b.memory = V4L2_MEMORY_MMAP;
        b.index = i;
        b.length = 1;
        b.m.planes = &p;
        if (ioctl(e->fd, VIDIOC_QUERYBUF, &b) < 0) return false;
        e->out_bufs[i].len = p.length;
        e->out_bufs[i].ptr = mmap(NULL, p.length, PROT_READ | PROT_WRITE, MAP_SHARED,
                                  e->fd, p.m.mem_offset);
        if (e->out_bufs[i].ptr == MAP_FAILED) return false;
        memset(e->out_bufs[i].ptr, 128, p.length);
        e->out_free[i] = true;
    }

    memset(&req, 0, sizeof(req));
    req.count = IRIS_BUFS;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(e->fd, VIDIOC_REQBUFS, &req) < 0 || req.count < 2) return false;
    e->cap_count = req.count < IRIS_BUFS ? req.count : IRIS_BUFS;
    for (uint32_t i = 0; i < e->cap_count; i++) {
        struct v4l2_buffer b;
        struct v4l2_plane p;
        memset(&b, 0, sizeof(b));
        memset(&p, 0, sizeof(p));
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        b.memory = V4L2_MEMORY_MMAP;
        b.index = i;
        b.length = 1;
        b.m.planes = &p;
        if (ioctl(e->fd, VIDIOC_QUERYBUF, &b) < 0) return false;
        e->cap_bufs[i].len = p.length;
        e->cap_bufs[i].ptr = mmap(NULL, p.length, PROT_READ | PROT_WRITE, MAP_SHARED,
                                  e->fd, p.m.mem_offset);
        if (e->cap_bufs[i].ptr == MAP_FAILED) return false;
        if (ioctl(e->fd, VIDIOC_QBUF, &b) < 0) return false;
    }

    int t_cap = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    int t_out = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    if (ioctl(e->fd, VIDIOC_STREAMON, &t_cap) < 0) return false;
    if (ioctl(e->fd, VIDIOC_STREAMON, &t_out) < 0) return false;
    return true;
}

static void iris_drain_packets(IrisEncoder* e, IvfWriter* ivf, bool* got_eos) {
    for (;;) {
        struct v4l2_buffer b;
        struct v4l2_plane p;
        memset(&b, 0, sizeof(b));
        memset(&p, 0, sizeof(p));
        b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
        b.memory = V4L2_MEMORY_MMAP;
        b.length = 1;
        b.m.planes = &p;
        if (ioctl(e->fd, VIDIOC_DQBUF, &b) == 0) {
            if (b.index < e->out_count) e->out_free[b.index] = true;
        } else {
            break;
        }
    }

    for (;;) {
        struct v4l2_buffer b;
        struct v4l2_plane p;
        memset(&b, 0, sizeof(b));
        memset(&p, 0, sizeof(p));
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        b.memory = V4L2_MEMORY_MMAP;
        b.length = 1;
        b.m.planes = &p;
        if (ioctl(e->fd, VIDIOC_DQBUF, &b) < 0) break;

        uint32_t used = p.bytesused;
        const uint8_t* data = (const uint8_t*)e->cap_bufs[b.index].ptr + p.data_offset;
        if (b.flags & V4L2_BUF_FLAG_LAST) {
            if (got_eos) *got_eos = true;
        }
        if (used > 0) {
            if (is_parameter_set_only_au(data, used, e->hevc) && used <= sizeof(e->codec_cfg)) {
                memcpy(e->codec_cfg, data, used);
                e->codec_cfg_len = used;
            } else {
                uint64_t pts_ns = (uint64_t)b.timestamp.tv_sec * 1000000000ULL +
                                  (uint64_t)b.timestamp.tv_usec * 1000ULL;
                if (!e->have_first_pts) {
                    e->first_pts_ns = pts_ns;
                    e->have_first_pts = true;
                }
                uint64_t rel_us = pts_ns >= e->first_pts_ns ? (pts_ns - e->first_pts_ns) / 1000ULL : 0ULL;
                if (e->codec_cfg_len > 0) {
                    size_t tot = e->codec_cfg_len + used;
                    uint8_t* merged = (uint8_t*)malloc(tot);
                    if (merged) {
                        memcpy(merged, e->codec_cfg, e->codec_cfg_len);
                        memcpy(merged + e->codec_cfg_len, data, used);
                        ivf_write_frame(ivf, merged, (uint32_t)tot, rel_us);
                        free(merged);
                    }
                    e->codec_cfg_len = 0;
                } else {
                    ivf_write_frame(ivf, data, used, rel_us);
                }
            }
        }
        if (!(b.flags & V4L2_BUF_FLAG_LAST)) {
            (void)ioctl(e->fd, VIDIOC_QBUF, &b);
        }
    }
}

static int iris_acquire_out_slot(IrisEncoder* e, IvfWriter* ivf) {
    for (int tries = 0; tries < 50; tries++) {
        iris_drain_packets(e, ivf, NULL);
        for (uint32_t i = 0; i < e->out_count; i++) {
            if (e->out_free[i]) return (int)i;
        }
        struct pollfd pfd = {e->fd, POLLOUT | POLLIN, 0};
        (void)poll(&pfd, 1, 5);
    }
    return -1;
}

static bool iris_submit_slot(IrisEncoder* e, int slot, uint64_t frame_pts_ns, IvfWriter* ivf) {
    struct v4l2_buffer b;
    struct v4l2_plane p;
    memset(&b, 0, sizeof(b));
    memset(&p, 0, sizeof(p));
    b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    b.memory = V4L2_MEMORY_MMAP;
    b.index = (uint32_t)slot;
    b.flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
    b.timestamp.tv_sec = (time_t)(frame_pts_ns / 1000000000ULL);
    b.timestamp.tv_usec = (suseconds_t)((frame_pts_ns % 1000000000ULL) / 1000ULL);
    b.length = 1;
    b.m.planes = &p;
    p.bytesused = (uint32_t)((size_t)e->stride * (size_t)e->aligned_h * 3u / 2u);
    p.length = (uint32_t)e->out_bufs[slot].len;
    if (ioctl(e->fd, VIDIOC_QBUF, &b) < 0) return false;
    e->out_free[slot] = false;
    iris_drain_packets(e, ivf, NULL);
    return true;
}

static void iris_flush_and_close(IrisEncoder* e, IvfWriter* ivf) {
    if (e->fd < 0) return;
    struct v4l2_encoder_cmd cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.cmd = V4L2_ENC_CMD_STOP;
    (void)ioctl(e->fd, VIDIOC_ENCODER_CMD, &cmd);
    bool eos = false;
    uint64_t deadline = mono_ns() + 500000000ULL;
    while (!eos && mono_ns() < deadline) {
        iris_drain_packets(e, ivf, &eos);
        if (eos) break;
        struct pollfd pfd = {e->fd, POLLIN, 0};
        if (poll(&pfd, 1, 15) <= 0) break;
    }
    int t_out = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    int t_cap = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    (void)ioctl(e->fd, VIDIOC_STREAMOFF, &t_out);
    (void)ioctl(e->fd, VIDIOC_STREAMOFF, &t_cap);
    for (uint32_t i = 0; i < e->out_count; i++) {
        if (e->out_bufs[i].ptr && e->out_bufs[i].ptr != MAP_FAILED)
            munmap(e->out_bufs[i].ptr, e->out_bufs[i].len);
    }
    for (uint32_t i = 0; i < e->cap_count; i++) {
        if (e->cap_bufs[i].ptr && e->cap_bufs[i].ptr != MAP_FAILED)
            munmap(e->cap_bufs[i].ptr, e->cap_bufs[i].len);
    }
    close(e->fd);
    e->fd = -1;
}

// -----------------------------------------------------------------------------
// SteamVR Environment Import + OpenVR / Vulkan Dynamic Loader
// -----------------------------------------------------------------------------

static void import_vrcompositor_env(void) {
    DIR* d = opendir("/proc");
    if (!d) return;
    struct dirent* de;
    while ((de = readdir(d)) != NULL) {
        if (!isdigit((unsigned char)de->d_name[0])) continue;
        char cpath[300], comm[64] = {0};
        snprintf(cpath, sizeof(cpath), "/proc/%s/comm", de->d_name);
        FILE* cf = fopen(cpath, "r");
        if (!cf) continue;
        (void)fgets(comm, sizeof(comm), cf);
        fclose(cf);
        size_t cl = strlen(comm);
        if (cl > 0 && comm[cl - 1] == '\n') comm[cl - 1] = '\0';
        if (strcmp(comm, "vrcompositor") != 0) continue;

        char epath[300];
        snprintf(epath, sizeof(epath), "/proc/%s/environ", de->d_name);
        int fd = open(epath, O_RDONLY);
        if (fd < 0) break;
        char buf[32768];
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n > 0) {
            buf[n] = '\0';
            for (ssize_t pos = 0; pos < n;) {
                char* kv = buf + pos;
                size_t len = strlen(kv);
                pos += (ssize_t)len + 1;
                char* eq = strchr(kv, '=');
                if (!eq) continue;
                *eq = '\0';
                const char* k = kv;
                const char* v = eq + 1;
                if (strcmp(k, "XDG_RUNTIME_DIR") == 0 || strcmp(k, "HOME") == 0 ||
                    strcmp(k, "DISPLAY") == 0 || strcmp(k, "WAYLAND_DISPLAY") == 0 ||
                    strncmp(k, "VR_", 3) == 0 || strncmp(k, "STEAMVR_", 8) == 0 ||
                    strncmp(k, "PRESSURE_VESSEL_", 16) == 0) {
                    setenv(k, v, 0);
                }
            }
        }
        break;
    }
    closedir(d);
}

typedef struct {
    VkInstance m_pInstance;
    VkDevice m_pDevice;
    VkPhysicalDevice m_pPhysicalDevice;
    VkQueue m_pQueue;
    uint32_t m_uQueueFamilyIndex;
} VRVulkanDevice_t;

typedef struct {
    uint64_t m_nImage;
    VkDevice m_pDevice;
    VkPhysicalDevice m_pPhysicalDevice;
    VkInstance m_pInstance;
    VkQueue m_pQueue;
    uint32_t m_nQueueFamilyIndex;
    uint32_t m_nWidth;
    uint32_t m_nHeight;
    uint32_t m_nFormat;
    uint32_t m_nSampleCount;
} VRVulkanTextureData_t;

typedef struct {
    void* handle;
    int32_t eType;
} VRNativeDevice_t;

typedef struct {
    void* handle;
    int32_t eType;
    int32_t eColorSpace;
} OvrTexture_t;

typedef struct {
    float uMin, vMin, uMax, vMax;
} OvrTextureBounds_t;

typedef struct {
    uint64_t overlayHandle;
    OvrTexture_t texture;
    OvrTextureBounds_t textureBounds;
} VROverlayView_t;

#define VK_RING_SLOTS 3

typedef struct {
    void* lib;
    PFN_vkGetInstanceProcAddr GetInstanceProcAddr;
    PFN_vkEnumerateInstanceExtensionProperties EnumerateInstanceExtensionProperties;
    PFN_vkCreateInstance CreateInstance;
    PFN_vkDestroyInstance DestroyInstance;
    PFN_vkEnumeratePhysicalDevices EnumeratePhysicalDevices;
    PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties GetPhysicalDeviceQueueFamilyProperties;
    PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties;
    PFN_vkEnumerateDeviceExtensionProperties EnumerateDeviceExtensionProperties;
    PFN_vkCreateDevice CreateDevice;
    PFN_vkDestroyDevice DestroyDevice;
    PFN_vkGetDeviceQueue GetDeviceQueue;
    PFN_vkCreateCommandPool CreateCommandPool;
    PFN_vkDestroyCommandPool DestroyCommandPool;
    PFN_vkAllocateCommandBuffers AllocateCommandBuffers;
    PFN_vkResetCommandBuffer ResetCommandBuffer;
    PFN_vkBeginCommandBuffer BeginCommandBuffer;
    PFN_vkEndCommandBuffer EndCommandBuffer;
    PFN_vkCmdPipelineBarrier CmdPipelineBarrier;
    PFN_vkCmdCopyImageToBuffer CmdCopyImageToBuffer;
    PFN_vkCreateBuffer CreateBuffer;
    PFN_vkDestroyBuffer DestroyBuffer;
    PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements;
    PFN_vkAllocateMemory AllocateMemory;
    PFN_vkFreeMemory FreeMemory;
    PFN_vkBindBufferMemory BindBufferMemory;
    PFN_vkMapMemory MapMemory;
    PFN_vkInvalidateMappedMemoryRanges InvalidateMappedMemoryRanges;
    PFN_vkCreateFence CreateFence;
    PFN_vkDestroyFence DestroyFence;
    PFN_vkWaitForFences WaitForFences;
    PFN_vkResetFences ResetFences;
    PFN_vkQueueSubmit QueueSubmit;
    PFN_vkDeviceWaitIdle DeviceWaitIdle;

    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice device;
    VkQueue queue;
    uint32_t queue_family;
    VkCommandPool pool;
    VkCommandBuffer cmds[VK_RING_SLOTS];
    VkFence fences[VK_RING_SLOTS];
    VkBuffer bufs[VK_RING_SLOTS];
    VkDeviceMemory mems[VK_RING_SLOTS];
    void* mapped[VK_RING_SLOTS];
    VkDeviceSize buf_size;
    bool slot_valid[VK_RING_SLOTS];
    uint64_t slot_pts_ns[VK_RING_SLOTS];
    uint32_t slot_fmt[VK_RING_SLOTS];
    bool slot_vflip[VK_RING_SLOTS];
} VkReadback;

static bool vk_load_global(VkReadback* v) {
    memset(v, 0, sizeof(*v));
    v->lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!v->lib) return false;
    v->GetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)dlsym(v->lib, "vkGetInstanceProcAddr");
    if (!v->GetInstanceProcAddr) return false;
    v->EnumerateInstanceExtensionProperties = (PFN_vkEnumerateInstanceExtensionProperties)
        v->GetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties");
    v->CreateInstance = (PFN_vkCreateInstance)
        v->GetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance");
    return v->EnumerateInstanceExtensionProperties && v->CreateInstance;
}

static bool vk_init_device(VkReadback* v, const char* req_iexts, const char* (*get_dexts)(VkPhysicalDevice, char*, size_t)) {
    uint32_t ni_avail = 0;
    v->EnumerateInstanceExtensionProperties(NULL, &ni_avail, NULL);
    VkExtensionProperties* iavail = (VkExtensionProperties*)calloc(ni_avail ? ni_avail : 1, sizeof(*iavail));
    v->EnumerateInstanceExtensionProperties(NULL, &ni_avail, iavail);

    char ibuf[2048] = {0};
    if (req_iexts) snprintf(ibuf, sizeof(ibuf), "%s", req_iexts);
    const char* ienabled[32];
    uint32_t ni = 0;
    for (char* tok = strtok(ibuf, " "); tok && ni < 32; tok = strtok(NULL, " ")) {
        for (uint32_t j = 0; j < ni_avail; j++) {
            if (strcmp(tok, iavail[j].extensionName) == 0) {
                ienabled[ni++] = tok;
                break;
            }
        }
    }

    VkApplicationInfo ai;
    memset(&ai, 0, sizeof(ai));
    ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    ai.pApplicationName = "sf_vr_record";
    ai.applicationVersion = 1;
    ai.pEngineName = "sf_vr_record";
    ai.apiVersion = VK_API_VERSION_1_2;

    VkInstanceCreateInfo ici;
    memset(&ici, 0, sizeof(ici));
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &ai;
    ici.enabledExtensionCount = ni;
    ici.ppEnabledExtensionNames = ienabled;
    VkResult r = v->CreateInstance(&ici, NULL, &v->instance);
    free(iavail);
    if (r != VK_SUCCESS) return false;

#define LOAD_VK(fn) v->fn = (PFN_vk##fn)v->GetInstanceProcAddr(v->instance, "vk" #fn)
    LOAD_VK(DestroyInstance);
    LOAD_VK(EnumeratePhysicalDevices);
    LOAD_VK(GetPhysicalDeviceProperties);
    LOAD_VK(GetPhysicalDeviceQueueFamilyProperties);
    LOAD_VK(GetPhysicalDeviceMemoryProperties);
    LOAD_VK(EnumerateDeviceExtensionProperties);
    LOAD_VK(CreateDevice);
    LOAD_VK(DestroyDevice);
    LOAD_VK(GetDeviceQueue);
    LOAD_VK(CreateCommandPool);
    LOAD_VK(DestroyCommandPool);
    LOAD_VK(AllocateCommandBuffers);
    LOAD_VK(ResetCommandBuffer);
    LOAD_VK(BeginCommandBuffer);
    LOAD_VK(EndCommandBuffer);
    LOAD_VK(CmdPipelineBarrier);
    LOAD_VK(CmdCopyImageToBuffer);
    LOAD_VK(CreateBuffer);
    LOAD_VK(DestroyBuffer);
    LOAD_VK(GetBufferMemoryRequirements);
    LOAD_VK(AllocateMemory);
    LOAD_VK(FreeMemory);
    LOAD_VK(BindBufferMemory);
    LOAD_VK(MapMemory);
    LOAD_VK(InvalidateMappedMemoryRanges);
    LOAD_VK(CreateFence);
    LOAD_VK(DestroyFence);
    LOAD_VK(WaitForFences);
    LOAD_VK(ResetFences);
    LOAD_VK(QueueSubmit);
    LOAD_VK(DeviceWaitIdle);
#undef LOAD_VK

    uint32_t np = 0;
    v->EnumeratePhysicalDevices(v->instance, &np, NULL);
    if (np == 0) return false;
    VkPhysicalDevice devs[8];
    if (np > 8) np = 8;
    v->EnumeratePhysicalDevices(v->instance, &np, devs);
    v->phys = devs[0];
    for (uint32_t i = 0; i < np; i++) {
        VkPhysicalDeviceProperties pp;
        v->GetPhysicalDeviceProperties(devs[i], &pp);
        if (pp.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU) {
            v->phys = devs[i];
            break;
        }
    }

    uint32_t nq = 0;
    v->GetPhysicalDeviceQueueFamilyProperties(v->phys, &nq, NULL);
    VkQueueFamilyProperties qf[8];
    if (nq > 8) nq = 8;
    v->GetPhysicalDeviceQueueFamilyProperties(v->phys, &nq, qf);
    for (uint32_t i = 0; i < nq; i++) {
        if (qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            v->queue_family = i;
            break;
        }
    }

    uint32_t nd_avail = 0;
    v->EnumerateDeviceExtensionProperties(v->phys, NULL, &nd_avail, NULL);
    VkExtensionProperties* davail = (VkExtensionProperties*)calloc(nd_avail ? nd_avail : 1, sizeof(*davail));
    v->EnumerateDeviceExtensionProperties(v->phys, NULL, &nd_avail, davail);

    char dbuf[2048] = {0};
    if (get_dexts) get_dexts(v->phys, dbuf, sizeof(dbuf));
    const char* extra_dexts[] = {
        "VK_KHR_external_memory", "VK_KHR_external_memory_fd",
        "VK_KHR_external_semaphore", "VK_KHR_external_semaphore_fd",
        "VK_KHR_timeline_semaphore", "VK_KHR_dedicated_allocation",
        "VK_KHR_get_memory_requirements2", "VK_KHR_image_format_list",
    };
    const char* denabled[48];
    uint32_t nd = 0;
    for (char* tok = strtok(dbuf, " "); tok && nd < 40; tok = strtok(NULL, " ")) {
        for (uint32_t j = 0; j < nd_avail; j++) {
            if (strcmp(tok, davail[j].extensionName) == 0) {
                denabled[nd++] = davail[j].extensionName;
                break;
            }
        }
    }
    for (size_t k = 0; k < sizeof(extra_dexts) / sizeof(extra_dexts[0]) && nd < 48; k++) {
        bool dup = false;
        for (uint32_t m = 0; m < nd; m++) {
            if (strcmp(denabled[m], extra_dexts[k]) == 0) dup = true;
        }
        if (dup) continue;
        for (uint32_t j = 0; j < nd_avail; j++) {
            if (strcmp(extra_dexts[k], davail[j].extensionName) == 0) {
                denabled[nd++] = davail[j].extensionName;
                break;
            }
        }
    }

    // vrclient.so AcquireOverlayView submits a VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO
    // wait onto m_pQueue, so timelineSemaphore MUST be enabled on the VkDevice.
    VkPhysicalDeviceTimelineSemaphoreFeatures ts_feat;
    memset(&ts_feat, 0, sizeof(ts_feat));
    ts_feat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
    ts_feat.timelineSemaphore = VK_TRUE;

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci;
    memset(&qci, 0, sizeof(qci));
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = v->queue_family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;

    VkDeviceCreateInfo dci;
    memset(&dci, 0, sizeof(dci));
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = &ts_feat;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = nd;
    dci.ppEnabledExtensionNames = denabled;
    r = v->CreateDevice(v->phys, &dci, NULL, &v->device);
    free(davail);
    if (r != VK_SUCCESS) return false;
    v->GetDeviceQueue(v->device, v->queue_family, 0, &v->queue);

    VkCommandPoolCreateInfo cpci;
    memset(&cpci, 0, sizeof(cpci));
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = v->queue_family;
    if (v->CreateCommandPool(v->device, &cpci, NULL, &v->pool) != VK_SUCCESS) return false;

    VkCommandBufferAllocateInfo cbai;
    memset(&cbai, 0, sizeof(cbai));
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = v->pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = VK_RING_SLOTS;
    if (v->AllocateCommandBuffers(v->device, &cbai, v->cmds) != VK_SUCCESS) return false;

    VkFenceCreateInfo fci;
    memset(&fci, 0, sizeof(fci));
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    for (int i = 0; i < VK_RING_SLOTS; i++) {
        if (v->CreateFence(v->device, &fci, NULL, &v->fences[i]) != VK_SUCCESS) return false;
    }
    return true;
}

static bool vk_alloc_ring(VkReadback* v, uint32_t w, uint32_t h) {
    v->buf_size = (VkDeviceSize)w * (VkDeviceSize)h * 4u;
    VkPhysicalDeviceMemoryProperties mp;
    v->GetPhysicalDeviceMemoryProperties(v->phys, &mp);

    for (int i = 0; i < VK_RING_SLOTS; i++) {
        VkBufferCreateInfo bci;
        memset(&bci, 0, sizeof(bci));
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = v->buf_size;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (v->CreateBuffer(v->device, &bci, NULL, &v->bufs[i]) != VK_SUCCESS) return false;

        VkMemoryRequirements mr;
        v->GetBufferMemoryRequirements(v->device, v->bufs[i], &mr);
        uint32_t chosen = UINT32_MAX;
        // Prefer HOST_VISIBLE | HOST_CACHED for fast ARMv8 NEON vld4q_u8 reads on LPDDR5X
        const VkMemoryPropertyFlags pref = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        for (uint32_t t = 0; t < mp.memoryTypeCount; t++) {
            if ((mr.memoryTypeBits & (1u << t)) && (mp.memoryTypes[t].propertyFlags & pref) == pref) {
                chosen = t;
                break;
            }
        }
        if (chosen == UINT32_MAX) {
            for (uint32_t t = 0; t < mp.memoryTypeCount; t++) {
                if ((mr.memoryTypeBits & (1u << t)) &&
                    (mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
                    chosen = t;
                    break;
                }
            }
        }
        if (chosen == UINT32_MAX) return false;

        VkMemoryAllocateInfo mai;
        memset(&mai, 0, sizeof(mai));
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = chosen;
        if (v->AllocateMemory(v->device, &mai, NULL, &v->mems[i]) != VK_SUCCESS) return false;
        if (v->BindBufferMemory(v->device, v->bufs[i], v->mems[i], 0) != VK_SUCCESS) return false;
        if (v->MapMemory(v->device, v->mems[i], 0, v->buf_size, 0, &v->mapped[i]) != VK_SUCCESS) return false;
    }
    return true;
}

static bool vk_submit_copy(VkReadback* v, int slot, VkImage src_img, uint32_t w, uint32_t h,
                           uint32_t fmt, bool vflip, uint64_t pts_ns) {
    v->WaitForFences(v->device, 1, &v->fences[slot], VK_TRUE, 100000000ULL);
    v->ResetFences(v->device, 1, &v->fences[slot]);
    v->ResetCommandBuffer(v->cmds[slot], 0);

    VkCommandBufferBeginInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    v->BeginCommandBuffer(v->cmds[slot], &bi);

    // Memory barrier without layout transition so Turnip preserves external UBWC state intact.
    VkMemoryBarrier mb;
    memset(&mb, 0, sizeof(mb));
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    v->CmdPipelineBarrier(v->cmds[slot], VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);

    VkBufferImageCopy reg;
    memset(&reg, 0, sizeof(reg));
    reg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    reg.imageSubresource.layerCount = 1;
    reg.imageExtent.width = w;
    reg.imageExtent.height = h;
    reg.imageExtent.depth = 1;
    v->CmdCopyImageToBuffer(v->cmds[slot], src_img, VK_IMAGE_LAYOUT_GENERAL, v->bufs[slot], 1, &reg);

    VkMemoryBarrier mb_host;
    memset(&mb_host, 0, sizeof(mb_host));
    mb_host.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb_host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb_host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    v->CmdPipelineBarrier(v->cmds[slot], VK_PIPELINE_STAGE_TRANSFER_BIT,
                          VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb_host, 0, NULL, 0, NULL);
    v->EndCommandBuffer(v->cmds[slot]);

    VkSubmitInfo si;
    memset(&si, 0, sizeof(si));
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &v->cmds[slot];
    if (v->QueueSubmit(v->queue, 1, &si, v->fences[slot]) != VK_SUCCESS) return false;

    v->slot_valid[slot] = true;
    v->slot_pts_ns[slot] = pts_ns;
    v->slot_fmt[slot] = fmt;
    v->slot_vflip[slot] = vflip;
    return true;
}

static bool vk_harvest_slot(VkReadback* v, int slot, uint32_t w, uint32_t h,
                            IrisEncoder* enc, IvfWriter* ivf, uint64_t* neon_ns_acc) {
    if (!v->slot_valid[slot]) return true;
    v->WaitForFences(v->device, 1, &v->fences[slot], VK_TRUE, 250000000ULL);
    VkMappedMemoryRange rng;
    memset(&rng, 0, sizeof(rng));
    rng.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
    rng.memory = v->mems[slot];
    rng.size = VK_WHOLE_SIZE;
    v->InvalidateMappedMemoryRanges(v->device, 1, &rng);

    int eslot = iris_acquire_out_slot(enc, ivf);
    if (eslot >= 0) {
        uint8_t* dst_y = (uint8_t*)enc->out_bufs[eslot].ptr;
        uint8_t* dst_uv = dst_y + (size_t)enc->stride * (size_t)enc->aligned_h;
        uint32_t fmt = v->slot_fmt[slot];
        bool is_bgra = (fmt == 44u || fmt == 50u || fmt == 45u || fmt == 46u);
        uint64_t t0 = mono_ns();
        rgba_to_nv12_bt709((const uint8_t*)v->mapped[slot], (int)(w * 4u), (int)w, (int)h,
                           is_bgra, v->slot_vflip[slot], dst_y, dst_uv, enc->stride);
        *neon_ns_acc += (mono_ns() - t0);
        (void)iris_submit_slot(enc, eslot, v->slot_pts_ns[slot], ivf);
    }
    v->slot_valid[slot] = false;
    return true;
}

static void vk_destroy(VkReadback* v) {
    if (v->device) {
        v->DeviceWaitIdle(v->device);
        for (int i = 0; i < VK_RING_SLOTS; i++) {
            if (v->fences[i]) v->DestroyFence(v->device, v->fences[i], NULL);
            if (v->bufs[i]) v->DestroyBuffer(v->device, v->bufs[i], NULL);
            if (v->mems[i]) v->FreeMemory(v->device, v->mems[i], NULL);
        }
        if (v->pool) v->DestroyCommandPool(v->device, v->pool, NULL);
        v->DestroyDevice(v->device, NULL);
    }
    if (v->instance && v->DestroyInstance) v->DestroyInstance(v->instance, NULL);
    if (v->lib) dlclose(v->lib);
    memset(v, 0, sizeof(*v));
}

// -----------------------------------------------------------------------------
// Surfaceless EGL + Triple-Buffered Async PBO Readback (UBWC-safe, 60+ FPS)
// -----------------------------------------------------------------------------

#define PBO_RING_SLOTS 3

typedef struct {
    void* egl_lib;
    void* gl_lib;
    void* dpy;
    void* ctx;
    void* (*eglGetDisplay)(void*);
    int (*eglInitialize)(void*, int*, int*);
    int (*eglChooseConfig)(void*, const int*, void**, int, int*);
    int (*eglBindAPI)(unsigned int);
    void* (*eglCreateContext)(void*, void*, void*, const int*);
    int (*eglMakeCurrent)(void*, void*, void*, void*);
    int (*eglDestroyContext)(void*, void*);
    int (*eglTerminate)(void*);
    void* (*eglGetProcAddress)(const char*);

    void (*glBindTexture)(unsigned int, unsigned int);
    void (*glGetTexLevelParameteriv)(unsigned int, int, unsigned int, int*);
    void (*glPixelStorei)(unsigned int, int);
    void (*glGetTexImage)(unsigned int, int, unsigned int, unsigned int, void*);
    void (*glFlush)(void);
    void (*glGenBuffers)(int, unsigned int*);
    void (*glDeleteBuffers)(int, const unsigned int*);
    void (*glBindBuffer)(unsigned int, unsigned int);
    void (*glBufferData)(unsigned int, ptrdiff_t, const void*, unsigned int);
    void* (*glMapBufferRange)(unsigned int, ptrdiff_t, ptrdiff_t, unsigned int);
    unsigned char (*glUnmapBuffer)(unsigned int);

    unsigned int pbos[PBO_RING_SLOTS];
    size_t pbo_bytes;
    int tex_w;
    int tex_h;
    bool slot_valid[PBO_RING_SLOTS];
    bool slot_vflip[PBO_RING_SLOTS];
    int slot_x0[PBO_RING_SLOTS];
    int slot_y0[PBO_RING_SLOTS];
    uint64_t slot_pts_ns[PBO_RING_SLOTS];
} EglPboReadback;

static void* load_gl_sym(EglPboReadback* g, const char* name) {
    void* p = g->gl_lib ? dlsym(g->gl_lib, name) : NULL;
    if (!p && g->eglGetProcAddress) p = g->eglGetProcAddress(name);
    return p;
}

static bool egl_pbo_init(EglPboReadback* g) {
    memset(g, 0, sizeof(*g));
    g->egl_lib = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
    g->gl_lib = dlopen("libGL.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!g->egl_lib || !g->gl_lib) return false;

    g->eglGetDisplay = (void* (*)(void*))dlsym(g->egl_lib, "eglGetDisplay");
    g->eglInitialize = (int (*)(void*, int*, int*))dlsym(g->egl_lib, "eglInitialize");
    g->eglChooseConfig = (int (*)(void*, const int*, void**, int, int*))dlsym(g->egl_lib, "eglChooseConfig");
    g->eglBindAPI = (int (*)(unsigned int))dlsym(g->egl_lib, "eglBindAPI");
    g->eglCreateContext = (void* (*)(void*, void*, void*, const int*))dlsym(g->egl_lib, "eglCreateContext");
    g->eglMakeCurrent = (int (*)(void*, void*, void*, void*))dlsym(g->egl_lib, "eglMakeCurrent");
    g->eglDestroyContext = (int (*)(void*, void*))dlsym(g->egl_lib, "eglDestroyContext");
    g->eglTerminate = (int (*)(void*))dlsym(g->egl_lib, "eglTerminate");
    g->eglGetProcAddress = (void* (*)(const char*))dlsym(g->egl_lib, "eglGetProcAddress");
    if (!g->eglGetDisplay || !g->eglInitialize || !g->eglChooseConfig ||
        !g->eglBindAPI || !g->eglCreateContext || !g->eglMakeCurrent) return false;

    g->dpy = g->eglGetDisplay(NULL);
    int maj = 0, min = 0;
    if (!g->dpy || !g->eglInitialize(g->dpy, &maj, &min)) {
        setenv("EGL_PLATFORM", "surfaceless", 1);
        g->dpy = g->eglGetDisplay(NULL);
        if (!g->dpy || !g->eglInitialize(g->dpy, &maj, &min)) return false;
    }
    void* cfg = NULL;
    int ncfg = 0;
    (void)g->eglChooseConfig(g->dpy, NULL, &cfg, 1, &ncfg);
    if (!g->eglBindAPI(0x30A2u /* EGL_OPENGL_API */)) return false;
    const int attribs[] = {0x3098 /* EGL_CONTEXT_CLIENT_VERSION */, 2, 0x3038 /* EGL_NONE */};
    g->ctx = g->eglCreateContext(g->dpy, cfg, NULL, attribs);
    if (!g->ctx || !g->eglMakeCurrent(g->dpy, NULL, NULL, g->ctx)) return false;

    g->glBindTexture = (void (*)(unsigned int, unsigned int))load_gl_sym(g, "glBindTexture");
    g->glGetTexLevelParameteriv = (void (*)(unsigned int, int, unsigned int, int*))load_gl_sym(g, "glGetTexLevelParameteriv");
    g->glPixelStorei = (void (*)(unsigned int, int))load_gl_sym(g, "glPixelStorei");
    g->glGetTexImage = (void (*)(unsigned int, int, unsigned int, unsigned int, void*))load_gl_sym(g, "glGetTexImage");
    g->glFlush = (void (*)(void))load_gl_sym(g, "glFlush");
    g->glGenBuffers = (void (*)(int, unsigned int*))load_gl_sym(g, "glGenBuffers");
    g->glDeleteBuffers = (void (*)(int, const unsigned int*))load_gl_sym(g, "glDeleteBuffers");
    g->glBindBuffer = (void (*)(unsigned int, unsigned int))load_gl_sym(g, "glBindBuffer");
    g->glBufferData = (void (*)(unsigned int, ptrdiff_t, const void*, unsigned int))load_gl_sym(g, "glBufferData");
    g->glMapBufferRange = (void* (*)(unsigned int, ptrdiff_t, ptrdiff_t, unsigned int))load_gl_sym(g, "glMapBufferRange");
    g->glUnmapBuffer = (unsigned char (*)(unsigned int))load_gl_sym(g, "glUnmapBuffer");

    if (!g->glBindTexture || !g->glGetTexLevelParameteriv || !g->glPixelStorei ||
        !g->glGetTexImage || !g->glFlush || !g->glGenBuffers || !g->glBindBuffer ||
        !g->glBufferData || !g->glMapBufferRange || !g->glUnmapBuffer) return false;
    g->glPixelStorei(0x0D05u /* GL_PACK_ALIGNMENT */, 1);
    return true;
}

static void egl_pbo_alloc(EglPboReadback* g, int tex_w, int tex_h) {
    g->tex_w = tex_w;
    g->tex_h = tex_h;
    g->pbo_bytes = (size_t)tex_w * (size_t)tex_h * 4u;
    g->glGenBuffers(PBO_RING_SLOTS, g->pbos);
    for (int i = 0; i < PBO_RING_SLOTS; i++) {
        g->glBindBuffer(0x88EBu /* GL_PIXEL_PACK_BUFFER */, g->pbos[i]);
        g->glBufferData(0x88EBu /* GL_PIXEL_PACK_BUFFER */, (ptrdiff_t)g->pbo_bytes, NULL,
                        0x88E1u /* GL_STREAM_READ */);
    }
    g->glBindBuffer(0x88EBu, 0);
}

static void egl_pbo_harvest(EglPboReadback* g, int slot, int out_w, int out_h,
                            IrisEncoder* enc, IvfWriter* ivf, uint64_t* neon_ns_acc) {
    if (!g->slot_valid[slot]) return;
    g->glBindBuffer(0x88EBu /* GL_PIXEL_PACK_BUFFER */, g->pbos[slot]);
    const uint8_t* ptr = (const uint8_t*)g->glMapBufferRange(
        0x88EBu, 0, (ptrdiff_t)g->pbo_bytes, 0x0001u /* GL_MAP_READ_BIT */);
    if (ptr) {
        int eslot = iris_acquire_out_slot(enc, ivf);
        if (eslot >= 0) {
            uint8_t* dst_y = (uint8_t*)enc->out_bufs[eslot].ptr;
            uint8_t* dst_uv = dst_y + (size_t)enc->stride * (size_t)enc->aligned_h;
            int x0 = g->slot_x0[slot];
            int y0 = g->slot_y0[slot];
            if (x0 < 0) x0 = 0;
            if (y0 < 0) y0 = 0;
            if (x0 + out_w > g->tex_w) x0 = 0;
            if (y0 + out_h > g->tex_h) y0 = 0;
            const uint8_t* sub = ptr + ((size_t)y0 * (size_t)g->tex_w + (size_t)x0) * 4u;
            uint64_t t0 = mono_ns();
            rgba_to_nv12_bt709(sub, g->tex_w * 4, out_w, out_h, false, g->slot_vflip[slot], dst_y, dst_uv, enc->stride);
            *neon_ns_acc += (mono_ns() - t0);
            (void)iris_submit_slot(enc, eslot, g->slot_pts_ns[slot], ivf);
        }
        g->glUnmapBuffer(0x88EBu);
    }
    g->glBindBuffer(0x88EBu, 0);
    g->slot_valid[slot] = false;
}

static void egl_pbo_destroy(EglPboReadback* g) {
    if (g->ctx && g->dpy) {
        if (g->pbos[0] && g->glDeleteBuffers) g->glDeleteBuffers(PBO_RING_SLOTS, g->pbos);
        if (g->eglMakeCurrent) g->eglMakeCurrent(g->dpy, NULL, NULL, NULL);
        if (g->eglDestroyContext) g->eglDestroyContext(g->dpy, g->ctx);
    }
    if (g->dpy && g->eglTerminate) g->eglTerminate(g->dpy);
    if (g->gl_lib) dlclose(g->gl_lib);
    if (g->egl_lib) dlclose(g->egl_lib);
    memset(g, 0, sizeof(*g));
}

// -----------------------------------------------------------------------------
// Synthetic Self-Test Pattern Generator (verifies NEON + Iris + IVF headless)
// -----------------------------------------------------------------------------

static void fill_test_pattern_rgba(uint8_t* rgba, int w, int h, int frame_idx) {
    static const uint8_t bars[8][3] = {
        {235, 235, 235}, {235, 235, 16}, {16, 235, 235}, {16, 235, 16},
        {235, 16, 235},  {235, 16, 16},  {16, 16, 235},  {24, 32, 44},
    };
    int split_x = (w / 4) + ((frame_idx * 12) % (w / 2));
    for (int y = 0; y < h; y++) {
        uint8_t* row = rgba + (size_t)y * (size_t)w * 4;
        for (int x = 0; x < w; x++) {
            int bi = (x * 8) / w;
            uint8_t r = bars[bi][0], g = bars[bi][1], b = bars[bi][2];
            if (y > (h * 3) / 4) {
                uint8_t luma = (uint8_t)((x * 255) / (w > 1 ? w - 1 : 1));
                r = g = b = luma;
            }
            if (x == split_x || x == split_x + 1) {
                r = 0; g = 255; b = 180;
            }
            if (((x + y + frame_idx * 4) % 64) == 0) {
                r = 255; g = 255; b = 255;
            }
            row[x * 4 + 0] = r;
            row[x * 4 + 1] = g;
            row[x * 4 + 2] = b;
            row[x * 4 + 3] = 255;
        }
    }
}

static void* g_ovr_comp = NULL;
static const char* query_ovr_dev_exts(VkPhysicalDevice pd, char* buf, size_t cap) {
    if (!g_ovr_comp) return buf;
    uint32_t (*GetDevExt)(VkPhysicalDevice, char*, uint32_t) =
        (uint32_t (*)(VkPhysicalDevice, char*, uint32_t))(((void**)g_ovr_comp)[40]);
    if (GetDevExt) GetDevExt(pd, buf, (uint32_t)cap);
    return buf;
}

static uint32_t find_active_steam_appid(void) {
    DIR* d = opendir("/proc");
    if (!d) return 0u;
    uint32_t found = 0u;
    struct dirent* e;
    while ((e = readdir(d)) != NULL) {
        int pid = atoi(e->d_name);
        if (pid <= 0) continue;
        char p[64], buf[1024];
        snprintf(p, sizeof(p), "/proc/%d/cmdline", pid);
        int fd = open(p, O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n <= 0) continue;
        buf[n] = 0;
        for (ssize_t i = 0; i < n; i++) {
            if (strncmp(buf + i, "AppId=", 6) == 0) {
                unsigned long v = strtoul(buf + i + 6, NULL, 10);
                if (v > 0 && v < 0xFFFFFFFFUL) {
                    found = (uint32_t)v;
                    break;
                }
            }
        }
        if (found) break;
    }
    closedir(d);
    return found;
}

static void usage(const char* argv0) {
    fprintf(stderr,
        "Usage: %s --output FILE.ivf [options]\n"
        "  --backend egl|vulkan|v4l2|self-test  Capture source (default: egl)\n"
        "  --overlay KEY                    Overlay key: system.HeadsetView (default) or 'window' for 1:1 Theater window\n"
        "  --width W --height H             Capture size (default: 1920x1080)\n"
        "  --fps N                          Max capture framerate (default: 60)\n"
        "  --bitrate-mbps N                 Hardware encoder target Mbps (default: 30)\n"
        "  --codec h264|hevc                Iris hardware codec (default: h264)\n"
        "  --eye left|right|both            HeadsetView eye selection (default: right)\n"
        "  --crop 0|1                       Crop single eye to 16:9 widescreen (default: 1)\n"
        "  --duration SEC                   Recording duration in seconds (0 = until 'q'/SIGINT)\n"
        "  --wait-timeout SEC               Max wait for HMD wake from standby (default: 30)\n"
        "  --enc-dev PATH                   V4L2 M2M encoder device (default: /dev/video-enc0)\n"
        "  --v4l2-dev PATH                  V4L2 mirror device for v4l2 backend (default: /dev/video99)\n",
        argv0);
}

int main(int argc, char** argv) {
    pin_little_cores();
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    const char* out_path = NULL;
    const char* backend = "egl";
    const char* overlay_arg = "system.HeadsetView";
    const char* enc_dev = "/dev/video-enc0";
    const char* v4l2_dev = "/dev/video99";
    int req_w = 1920;
    int req_h = 1080;
    int fps = 60;
    int bitrate_mbps = 30;
    bool hevc = false;
    int eye_mode = 1;  // 0=Left, 1=Right, 2=Both
    int crop_opt = -1;
    double duration_s = 10.0;
    double wait_timeout_s = 30.0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--output") == 0 && i + 1 < argc) out_path = argv[++i];
        else if (strcmp(argv[i], "--backend") == 0 && i + 1 < argc) backend = argv[++i];
        else if (strcmp(argv[i], "--overlay") == 0 && i + 1 < argc) overlay_arg = argv[++i];
        else if (strcmp(argv[i], "--self-test") == 0) backend = "self-test";
        else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) req_w = atoi(argv[++i]);
        else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) req_h = atoi(argv[++i]);
        else if (strcmp(argv[i], "--fps") == 0 && i + 1 < argc) fps = atoi(argv[++i]);
        else if (strcmp(argv[i], "--bitrate-mbps") == 0 && i + 1 < argc) bitrate_mbps = atoi(argv[++i]);
        else if (strcmp(argv[i], "--codec") == 0 && i + 1 < argc) hevc = (strcmp(argv[++i], "hevc") == 0);
        else if (strcmp(argv[i], "--eye") == 0 && i + 1 < argc) {
            const char* e = argv[++i];
            if (strcmp(e, "left") == 0) eye_mode = 0;
            else if (strcmp(e, "both") == 0) eye_mode = 2;
            else eye_mode = 1;
        }
        else if (strcmp(argv[i], "--crop") == 0 && i + 1 < argc) crop_opt = atoi(argv[++i]);
        else if (strcmp(argv[i], "--duration") == 0 && i + 1 < argc) duration_s = atof(argv[++i]);
        else if (strcmp(argv[i], "--wait-timeout") == 0 && i + 1 < argc) wait_timeout_s = atof(argv[++i]);
        else if (strcmp(argv[i], "--enc-dev") == 0 && i + 1 < argc) enc_dev = argv[++i];
        else if (strcmp(argv[i], "--v4l2-dev") == 0 && i + 1 < argc) v4l2_dev = argv[++i];
        else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "sf_vr_record: unknown argument '%s'\n", argv[i]);
            usage(argv[0]);
            return 2;
        }
    }

    if (!out_path || req_w < 96 || req_h < 96 || (req_w & 1) || (req_h & 1)) {
        usage(argv[0]);
        return 2;
    }
    bool want_crop = (crop_opt >= 0) ? (crop_opt != 0) : (eye_mode != 2 && req_w != req_h);
    int bitrate_bps = bitrate_mbps * 1000000;
    uint64_t period_ns = 1000000000ULL / (uint64_t)(fps > 0 ? fps : 60);

    // ---- Mode 1: Headless hardware conformance self-test ----
    if (strcmp(backend, "self-test") == 0) {
        IrisEncoder enc;
        IvfWriter ivf;
        if (!iris_init(&enc, enc_dev, req_w, req_h, fps, bitrate_bps, hevc)) return 1;
        if (!ivf_open(&ivf, out_path, hevc, (uint16_t)req_w, (uint16_t)req_h)) {
            iris_flush_and_close(&enc, &ivf);
            return 1;
        }
        uint8_t* rgba = (uint8_t*)malloc((size_t)req_w * (size_t)req_h * 4u);
        int total_frames = (int)(duration_s > 0.0 ? duration_s * fps : 60);
        if (total_frames < 1) total_frames = 60;
        uint64_t t_start = mono_ns();
        uint64_t neon_ns = 0;
        for (int f = 0; f < total_frames && !g_stop; f++) {
            fill_test_pattern_rgba(rgba, req_w, req_h, f);
            int slot = iris_acquire_out_slot(&enc, &ivf);
            if (slot >= 0) {
                uint8_t* dy = (uint8_t*)enc.out_bufs[slot].ptr;
                uint8_t* duv = dy + (size_t)enc.stride * (size_t)enc.aligned_h;
                uint64_t tn0 = mono_ns();
                rgba_to_nv12_bt709(rgba, req_w * 4, req_w, req_h, false, false, dy, duv, enc.stride);
                neon_ns += (mono_ns() - tn0);
                uint64_t pts_ns = t_start + (uint64_t)f * period_ns;
                iris_submit_slot(&enc, slot, pts_ns, &ivf);
            }
        }
        uint64_t t_end = mono_ns();
        iris_flush_and_close(&enc, &ivf);
        uint32_t nframes = ivf.frames;
        uint64_t nbytes = ivf.bytes;
        ivf_close(&ivf);
        free(rgba);
        double wall_s = (double)(t_end - t_start) / 1e9;
        printf("{\"ok\":true,\"backend\":\"self-test\",\"codec\":\"%s\",\"width\":%d,\"height\":%d,"
               "\"frames\":%u,\"bytes\":%llu,\"wall_s\":%.4f,\"encode_fps\":%.1f,\"neon_avg_ms\":%.3f,"
               "\"first_pts_ns\":%llu,\"end_mono_ns\":%llu}\n",
               hevc ? "hevc" : "h264", req_w, req_h, nframes, (unsigned long long)nbytes,
               wall_s, wall_s > 0 ? nframes / wall_s : 0.0,
               nframes > 0 ? ((double)neon_ns / 1e6) / nframes : 0.0,
               (unsigned long long)t_start, (unsigned long long)t_end);
        return nframes > 0 ? 0 : 1;
    }

    // ---- Import SteamVR session environment & initialize OpenVR ----
    import_vrcompositor_env();
    void* ovr_lib = dlopen("/opt/steamvr/bin/linuxarm64/libopenvr_api.so", RTLD_NOW | RTLD_LOCAL);
    if (!ovr_lib) {
        fprintf(stderr, "sf_vr_record: dlopen(libopenvr_api.so) failed: %s\n", dlerror());
        return 1;
    }
    uint32_t (*VR_InitInternal2)(int*, int, const char*) =
        (uint32_t (*)(int*, int, const char*))dlsym(ovr_lib, "VR_InitInternal2");
    void (*VR_ShutdownInternal)(void) = (void (*)(void))dlsym(ovr_lib, "VR_ShutdownInternal");
    void* (*VR_GetGenericInterface)(const char*, int*) =
        (void* (*)(const char*, int*))dlsym(ovr_lib, "VR_GetGenericInterface");

    int ovr_err = 0;
    VR_InitInternal2(&ovr_err, 3, "{\"is_system_process\":true}");
    if (ovr_err != 0) {
        fprintf(stderr, "sf_vr_record: VR_InitInternal2 failed (EVRInitError=%d)\n", ovr_err);
        dlclose(ovr_lib);
        return 1;
    }

    void** hv = (void**)VR_GetGenericInterface("FnTable:IVRHeadsetView_001", &ovr_err);
    void (*HV_SetSize)(uint32_t, uint32_t) = hv ? (void (*)(uint32_t, uint32_t))hv[0] : NULL;
    void (*HV_GetSize)(uint32_t*, uint32_t*) = hv ? (void (*)(uint32_t*, uint32_t*))hv[1] : NULL;
    void (*HV_SetMode)(int) = hv ? (void (*)(int))hv[2] : NULL;
    int (*HV_GetMode)(void) = hv ? (int (*)(void))hv[3] : NULL;
    void (*HV_SetCrop)(bool) = hv ? (void (*)(bool))hv[4] : NULL;
    bool (*HV_GetCrop)(void) = hv ? (bool (*)(void))hv[5] : NULL;

    bool is_headset_view = (strcmp(overlay_arg, "system.HeadsetView") == 0);
    bool is_auto_window = (strcmp(overlay_arg, "window") == 0 ||
                           strcmp(overlay_arg, "auto") == 0 ||
                           strcmp(overlay_arg, "desktopgame") == 0);

    uint32_t orig_w = 1920, orig_h = 1080;
    int orig_mode = 0;
    bool orig_crop = false;
    if (hv && is_headset_view) {
        HV_GetSize(&orig_w, &orig_h);
        orig_mode = HV_GetMode();
        orig_crop = HV_GetCrop();
        HV_SetSize((uint32_t)req_w, (uint32_t)req_h);
        HV_SetMode(eye_mode);
        HV_SetCrop(want_crop);
    }

    int exit_code = 0;

    // Mode 2: Surfaceless EGL + 3-Slot Async PBO (UBWC-accurate, 60 FPS, zero v4l2cam)
    if (strcmp(backend, "egl") == 0) {
        void** ov = (void**)VR_GetGenericInterface("FnTable:IVROverlay_027", &ovr_err);
        void** ovv = (void**)VR_GetGenericInterface("FnTable:IVROverlayView_003", &ovr_err);
        void** comp_vt = (void**)VR_GetGenericInterface("FnTable:IVRCompositor_027", &ovr_err);
        void** sys_vt = (void**)VR_GetGenericInterface("FnTable:IVRSystem_022", &ovr_err);
        if (!ov || !ovv) {
            fprintf(stderr, "sf_vr_record: missing OpenVR OverlayView interfaces\n");
            exit_code = 1;
            goto restore_hv;
        }
        void (*GetCumulativeStats)(uint32_t*, uint32_t) =
            comp_vt ? (void (*)(uint32_t*, uint32_t))comp_vt[11] : NULL;
        #pragma pack(push, 8)
        typedef struct {
            float m[3][4];
            float vVel[3];
            float vAngVel[3];
            int32_t eTrackingResult;
            bool bPoseIsValid;
            bool bDeviceIsConnected;
        } OvrPose_t;
        #pragma pack(pop)
        void (*GetPoses)(int32_t, float, OvrPose_t*, uint32_t) =
            sys_vt ? (void (*)(int32_t, float, OvrPose_t*, uint32_t))sys_vt[11] : NULL;
        uint32_t init_stats[28] = {0};
        if (GetCumulativeStats) GetCumulativeStats(init_stats, sizeof(init_stats));
        uint32_t base_presents = init_stats[1];  // Compositor_CumulativeStats::m_nNumFramePresents

        EglPboReadback gl;
        if (!egl_pbo_init(&gl)) {
            fprintf(stderr, "sf_vr_record: surfaceless EGL/PBO initialization failed\n");
            egl_pbo_destroy(&gl);
            exit_code = 1;
            goto restore_hv;
        }
        int (*FindOverlay)(const char*, uint64_t*) = (int (*)(const char*, uint64_t*))ov[0];
        int (*AcquireOverlayView)(uint64_t, VRNativeDevice_t*, VROverlayView_t*, uint32_t) =
            (int (*)(uint64_t, VRNativeDevice_t*, VROverlayView_t*, uint32_t))ovv[0];
        int (*ReleaseOverlayView)(VROverlayView_t*) = (int (*)(VROverlayView_t*))ovv[1];

        uint64_t ov_handle = 0;
        char chosen_key[128] = {0};
        if (!is_auto_window) {
            snprintf(chosen_key, sizeof(chosen_key), "%s", overlay_arg);
            if (FindOverlay(chosen_key, &ov_handle) != 0 || ov_handle == 0) {
                fprintf(stderr, "sf_vr_record: overlay '%s' not found\n", chosen_key);
                egl_pbo_destroy(&gl);
                exit_code = 1;
                goto restore_hv;
            }
        }

        int tex_w = 0, tex_h = 0, out_w = 0, out_h = 0;
        uint64_t wait_start = mono_ns();
        uint64_t awake_start = 0;
        uint64_t wait_limit_ns = (uint64_t)(wait_timeout_s * 1e9);
        bool printed_wait = false;
        while (!g_stop) {
            if (poll_stdin_quit()) { g_stop = 1; break; }
            if (is_auto_window && ov_handle == 0) {
                uint32_t aid = find_active_steam_appid();
                char dyn_key[96] = {0};
                if (aid > 0u) snprintf(dyn_key, sizeof(dyn_key), "valve.steam.desktopgame.%u", aid);
                const char* cands[6] = {
                    aid > 0u ? dyn_key : "valve.steam.desktopgame.0",
                    "valve.steam.desktopgame.0",
                    "valve.steam.desktopgame.1",
                    "valve.steam.desktopgame.2",
                    "valve.steam.desktopgame.3",
                    "valve.steam.desktopgame",
                };
                for (int ci = 0; ci < 6; ci++) {
                    uint64_t h = 0;
                    if (FindOverlay(cands[ci], &h) == 0 && h != 0) {
                        VROverlayView_t tv;
                        memset(&tv, 0, sizeof(tv));
                        if (AcquireOverlayView(h, NULL, &tv, sizeof(tv)) == 0 && tv.texture.handle) {
                            int tw = 0, th = 0;
                            gl.glBindTexture(0x0DE1u, (unsigned int)(uintptr_t)tv.texture.handle);
                            gl.glGetTexLevelParameteriv(0x0DE1u, 0, 0x1000u, &tw);
                            gl.glGetTexLevelParameteriv(0x0DE1u, 0, 0x1001u, &th);
                            gl.glBindTexture(0x0DE1u, 0);
                            ReleaseOverlayView(&tv);
                            if (tw >= 320 && th >= 240) {
                                ov_handle = h;
                                snprintf(chosen_key, sizeof(chosen_key), "%s", cands[ci]);
                                break;
                            }
                        } else if (tv.texture.handle) {
                            ReleaseOverlayView(&tv);
                        }
                    }
                }
            }

            uint32_t cur_stats[28] = {0};
            if (GetCumulativeStats) GetCumulativeStats(cur_stats, sizeof(cur_stats));
            OvrPose_t hmd_pose;
            memset(&hmd_pose, 0, sizeof(hmd_pose));
            if (GetPoses) GetPoses(1 /* TrackingUniverseStanding */, 0.0f, &hmd_pose, 1);
            bool hmd_presenting = !is_headset_view || !GetCumulativeStats ||
                                  (cur_stats[1] > base_presents + 2u) ||
                                  hmd_pose.bPoseIsValid;

            VROverlayView_t view;
            memset(&view, 0, sizeof(view));
            int aerr = (ov_handle != 0) ? AcquireOverlayView(ov_handle, NULL, &view, sizeof(view)) : -1;
            if (hmd_presenting && aerr == 0 && view.texture.handle) {
                if (awake_start == 0) awake_start = mono_ns();
                unsigned int tid = (unsigned int)(uintptr_t)view.texture.handle;
                gl.glBindTexture(0x0DE1u /* GL_TEXTURE_2D */, tid);
                gl.glGetTexLevelParameteriv(0x0DE1u, 0, 0x1000u /* GL_TEXTURE_WIDTH */, &tex_w);
                gl.glGetTexLevelParameteriv(0x0DE1u, 0, 0x1001u /* GL_TEXTURE_HEIGHT */, &tex_h);
                gl.glBindTexture(0x0DE1u, 0);
                float u0f = view.textureBounds.uMin < view.textureBounds.uMax ? view.textureBounds.uMin : view.textureBounds.uMax;
                float u1f = view.textureBounds.uMin > view.textureBounds.uMax ? view.textureBounds.uMin : view.textureBounds.uMax;
                float v0f = view.textureBounds.vMin < view.textureBounds.vMax ? view.textureBounds.vMin : view.textureBounds.vMax;
                float v1f = view.textureBounds.vMin > view.textureBounds.vMax ? view.textureBounds.vMin : view.textureBounds.vMax;
                int x0 = (int)(tex_w * u0f + 0.5f);
                int y0 = (int)(tex_h * v0f + 0.5f);
                int x1 = (int)(tex_w * u1f + 0.5f);
                int y1 = (int)(tex_h * v1f + 0.5f);
                out_w = (x1 - x0) & ~1;
                out_h = (y1 - y0) & ~1;
                if (out_w <= 0) out_w = tex_w & ~1;
                if (out_h <= 0) out_h = tex_h & ~1;
                ReleaseOverlayView(&view);
                if (!is_headset_view || (out_w == req_w && out_h == req_h) || (mono_ns() - awake_start) > 1500000000ULL) {
                    break;
                }
            } else {
                if (aerr == 0 && view.texture.handle) ReleaseOverlayView(&view);
                if (!printed_wait && (mono_ns() - wait_start) > 250000000ULL) {
                    fprintf(stderr, "sf_vr_record: waiting for active %s...\n",
                            is_headset_view ? "HMD view (wake/wear headset)" : "Theater game window");
                    fflush(stderr);
                    printed_wait = true;
                }
                if (wait_limit_ns > 0 && (mono_ns() - wait_start) > wait_limit_ns) {
                    fprintf(stderr, "sf_vr_record: timed out waiting for %s\n",
                            is_headset_view ? "HMD wake (standby)" : "active Theater game window");
                    egl_pbo_destroy(&gl);
                    exit_code = 3;
                    goto restore_hv;
                }
            }
            usleep(30000);
        }

        if (g_stop || tex_w < 96 || tex_h < 96 || out_w < 96 || out_h < 96) {
            egl_pbo_destroy(&gl);
            exit_code = 1;
            goto restore_hv;
        }

        int sq_dx = 0, sq_dy = 0;
        if (is_headset_view && req_w == req_h && out_w != out_h) {
            int sq = (out_w < out_h ? out_w : out_h) & ~1;
            sq_dx = (out_w - sq) / 2;
            sq_dy = (out_h - sq) / 2;
            out_w = sq;
            out_h = sq;
        }

        egl_pbo_alloc(&gl, tex_w, tex_h);
        IrisEncoder enc;
        IvfWriter ivf;
        if (!iris_init(&enc, enc_dev, out_w, out_h, fps, bitrate_bps, hevc) ||
            !ivf_open(&ivf, out_path, hevc, (uint16_t)out_w, (uint16_t)out_h)) {
            iris_flush_and_close(&enc, &ivf);
            ivf_close(&ivf);
            egl_pbo_destroy(&gl);
            exit_code = 1;
            goto restore_hv;
        }

        fprintf(stderr, "sf_vr_record: recording %s %dx%d (tex %dx%d) @ %d fps (%d Mbps %s, EGL-PBO->NEON->Iris, CPU 0-1)...\n",
                chosen_key, out_w, out_h, tex_w, tex_h, fps, bitrate_mbps, hevc ? "HEVC" : "H.264");
        fflush(stderr);

        uint64_t rec_start = mono_ns();
        uint64_t next_tick = rec_start;
        uint64_t dur_ns = duration_s > 0.0 ? (uint64_t)(duration_s * 1e9) : UINT64_MAX;
        uint64_t submitted = 0;
        uint64_t neon_ns = 0;

        while (!g_stop) {
            if (poll_stdin_quit()) break;
            uint64_t now = mono_ns();
            if (duration_s > 0.0 && (now - rec_start) >= dur_ns) break;

            int slot = (int)(submitted % PBO_RING_SLOTS);
            if (gl.slot_valid[slot]) {
                egl_pbo_harvest(&gl, slot, out_w, out_h, &enc, &ivf, &neon_ns);
            }

            VROverlayView_t view;
            memset(&view, 0, sizeof(view));
            int aerr = AcquireOverlayView(ov_handle, NULL, &view, sizeof(view));
            if (aerr == 0 && view.texture.handle) {
                unsigned int tid = (unsigned int)(uintptr_t)view.texture.handle;
                int cw = 0, ch = 0;
                gl.glBindTexture(0x0DE1u, tid);
                gl.glGetTexLevelParameteriv(0x0DE1u, 0, 0x1000u, &cw);
                gl.glGetTexLevelParameteriv(0x0DE1u, 0, 0x1001u, &ch);
                if (cw == tex_w && ch == tex_h) {
                    gl.glBindBuffer(0x88EBu /* GL_PIXEL_PACK_BUFFER */, gl.pbos[slot]);
                    gl.glGetTexImage(0x0DE1u, 0, 0x1908u /* GL_RGBA */, 0x1401u /* GL_UNSIGNED_BYTE */, (void*)0);
                    gl.glBindBuffer(0x88EBu, 0);
                    gl.glFlush();
                    float u0f = view.textureBounds.uMin < view.textureBounds.uMax ? view.textureBounds.uMin : view.textureBounds.uMax;
                    float v0f = view.textureBounds.vMin < view.textureBounds.vMax ? view.textureBounds.vMin : view.textureBounds.vMax;
                    gl.slot_x0[slot] = (int)(tex_w * u0f + 0.5f) + sq_dx;
                    gl.slot_y0[slot] = (int)(tex_h * v0f + 0.5f) + sq_dy;
                    gl.slot_vflip[slot] = (view.textureBounds.vMin > view.textureBounds.vMax);
                    gl.slot_pts_ns[slot] = mono_ns();
                    gl.slot_valid[slot] = true;
                    submitted++;
                }
                gl.glBindTexture(0x0DE1u, 0);
                ReleaseOverlayView(&view);
            }

            next_tick += period_ns;
            if (next_tick < mono_ns()) next_tick = mono_ns();
            sleep_until_ns(next_tick);
        }

        for (uint64_t k = (submitted >= PBO_RING_SLOTS ? submitted - PBO_RING_SLOTS : 0); k < submitted; k++) {
            int slot = (int)(k % PBO_RING_SLOTS);
            if (gl.slot_valid[slot]) {
                egl_pbo_harvest(&gl, slot, out_w, out_h, &enc, &ivf, &neon_ns);
            }
        }

        uint64_t rec_end = mono_ns();
        uint64_t first_pts = enc.have_first_pts ? enc.first_pts_ns : rec_start;
        iris_flush_and_close(&enc, &ivf);
        uint32_t nframes = ivf.frames;
        uint64_t nbytes = ivf.bytes;
        ivf_close(&ivf);
        egl_pbo_destroy(&gl);

        double wall_s = (double)(rec_end - first_pts) / 1e9;
        printf("{\"ok\":true,\"backend\":\"egl\",\"codec\":\"%s\",\"width\":%d,\"height\":%d,"
               "\"frames\":%u,\"bytes\":%llu,\"duration_s\":%.3f,\"avg_fps\":%.2f,"
               "\"avg_mbps\":%.2f,\"neon_avg_ms\":%.3f,\"first_pts_ns\":%llu,\"end_mono_ns\":%llu}\n",
               hevc ? "hevc" : "h264", out_w, out_h, nframes, (unsigned long long)nbytes,
               wall_s, wall_s > 0.0 ? nframes / wall_s : 0.0,
               wall_s > 0.0 ? (nbytes * 8.0 / 1e6) / wall_s : 0.0,
               nframes > 0 ? ((double)neon_ns / 1e6) / nframes : 0.0,
               (unsigned long long)first_pts, (unsigned long long)rec_end);
        fflush(stdout);
    } else if (strcmp(backend, "vulkan") == 0) {
        void** ov = (void**)VR_GetGenericInterface("FnTable:IVROverlay_027", &ovr_err);
        void** ovv = (void**)VR_GetGenericInterface("FnTable:IVROverlayView_003", &ovr_err);
        g_ovr_comp = VR_GetGenericInterface("FnTable:IVRCompositor_027", &ovr_err);
        if (!ov || !ovv || !g_ovr_comp) {
            fprintf(stderr, "sf_vr_record: missing OpenVR OverlayView/Compositor interfaces\n");
            exit_code = 1;
            goto restore_hv;
        }
        uint32_t (*GetInstExt)(char*, uint32_t) =
            (uint32_t (*)(char*, uint32_t))(((void**)g_ovr_comp)[39]);
        char iext_buf[2048] = {0};
        if (GetInstExt) GetInstExt(iext_buf, sizeof(iext_buf));

        VkReadback vk;
        if (!vk_load_global(&vk) || !vk_init_device(&vk, iext_buf, query_ovr_dev_exts)) {
            fprintf(stderr, "sf_vr_record: Vulkan initialization failed\n");
            vk_destroy(&vk);
            exit_code = 1;
            goto restore_hv;
        }

        int (*FindOverlay)(const char*, uint64_t*) = (int (*)(const char*, uint64_t*))ov[0];
        int (*AcquireOverlayView)(uint64_t, VRNativeDevice_t*, VROverlayView_t*, uint32_t) =
            (int (*)(uint64_t, VRNativeDevice_t*, VROverlayView_t*, uint32_t))ovv[0];
        int (*ReleaseOverlayView)(VROverlayView_t*) = (int (*)(VROverlayView_t*))ovv[1];

        uint64_t ov_handle = 0;
        if (FindOverlay("system.HeadsetView", &ov_handle) != 0 || ov_handle == 0) {
            fprintf(stderr, "sf_vr_record: system.HeadsetView overlay not found\n");
            vk_destroy(&vk);
            exit_code = 1;
            goto restore_hv;
        }

        VRVulkanDevice_t vr_vk_dev = {vk.instance, vk.device, vk.phys, vk.queue, vk.queue_family};
        VRNativeDevice_t nat_dev = {&vr_vk_dev, 1};  // DeviceType_Vulkan = 1

        // Wait for active HMD frame & target resolution settle
        uint32_t live_w = 0, live_h = 0;
        uint64_t wait_start = mono_ns();
        uint64_t wait_limit_ns = (uint64_t)(wait_timeout_s * 1e9);
        bool printed_wait = false;
        while (!g_stop) {
            if (poll_stdin_quit()) { g_stop = 1; break; }
            VROverlayView_t view;
            memset(&view, 0, sizeof(view));
            int aerr = AcquireOverlayView(ov_handle, &nat_dev, &view, sizeof(view));
            if (aerr == 0 && view.texture.handle) {
                VRVulkanTextureData_t* td = (VRVulkanTextureData_t*)view.texture.handle;
                live_w = td->m_nWidth;
                live_h = td->m_nHeight;
                ReleaseOverlayView(&view);
                if ((live_w == (uint32_t)req_w && live_h == (uint32_t)req_h) ||
                    (mono_ns() - wait_start) > 1500000000ULL) {
                    break;
                }
            } else {
                if (!printed_wait && (mono_ns() - wait_start) > 250000000ULL) {
                    fprintf(stderr, "sf_vr_record: waiting for active HMD view (wake/wear headset)...\n");
                    fflush(stderr);
                    printed_wait = true;
                }
                if (wait_limit_ns > 0 && (mono_ns() - wait_start) > wait_limit_ns) {
                    fprintf(stderr, "sf_vr_record: timed out waiting for HMD wake (standby)\n");
                    vk_destroy(&vk);
                    exit_code = 3;
                    goto restore_hv;
                }
            }
            usleep(30000);
        }

        if (g_stop || live_w == 0 || live_h == 0) {
            vk_destroy(&vk);
            exit_code = 1;
            goto restore_hv;
        }

        if (!vk_alloc_ring(&vk, live_w, live_h)) {
            fprintf(stderr, "sf_vr_record: failed to allocate %ux%u Vulkan staging ring\n", live_w, live_h);
            vk_destroy(&vk);
            exit_code = 1;
            goto restore_hv;
        }

        IrisEncoder enc;
        IvfWriter ivf;
        if (!iris_init(&enc, enc_dev, (int)live_w, (int)live_h, fps, bitrate_bps, hevc) ||
            !ivf_open(&ivf, out_path, hevc, (uint16_t)live_w, (uint16_t)live_h)) {
            iris_flush_and_close(&enc, &ivf);
            ivf_close(&ivf);
            vk_destroy(&vk);
            exit_code = 1;
            goto restore_hv;
        }

        fprintf(stderr, "sf_vr_record: recording %ux%u @ %d fps (%d Mbps %s, Vulkan->NEON->Iris, CPU 0-1)...\n",
                live_w, live_h, fps, bitrate_mbps, hevc ? "HEVC" : "H.264");
        fflush(stderr);

        uint64_t rec_start = mono_ns();
        uint64_t next_tick = rec_start;
        uint64_t dur_ns = duration_s > 0.0 ? (uint64_t)(duration_s * 1e9) : UINT64_MAX;
        uint64_t submitted = 0;
        uint64_t neon_ns = 0;

        while (!g_stop) {
            if (poll_stdin_quit()) break;
            uint64_t now = mono_ns();
            if (duration_s > 0.0 && (now - rec_start) >= dur_ns) break;

            int slot = (int)(submitted % VK_RING_SLOTS);
            if (vk.slot_valid[slot]) {
                vk_harvest_slot(&vk, slot, live_w, live_h, &enc, &ivf, &neon_ns);
            }

            VROverlayView_t view;
            memset(&view, 0, sizeof(view));
            int aerr = AcquireOverlayView(ov_handle, &nat_dev, &view, sizeof(view));
            if (aerr == 0 && view.texture.handle) {
                VRVulkanTextureData_t* td = (VRVulkanTextureData_t*)view.texture.handle;
                if (td->m_nWidth == live_w && td->m_nHeight == live_h && td->m_nImage != 0) {
                    bool vflip = view.textureBounds.vMin > view.textureBounds.vMax;
                    uint64_t pts_ns = mono_ns();
                    vk_submit_copy(&vk, slot, (VkImage)(uintptr_t)td->m_nImage,
                                   live_w, live_h, td->m_nFormat, vflip, pts_ns);
                    submitted++;
                }
                ReleaseOverlayView(&view);
            }

            next_tick += period_ns;
            if (next_tick < mono_ns()) next_tick = mono_ns();
            sleep_until_ns(next_tick);
        }

        // Drain remaining in-flight ring slots in submission order
        for (uint64_t k = (submitted >= VK_RING_SLOTS ? submitted - VK_RING_SLOTS : 0); k < submitted; k++) {
            int slot = (int)(k % VK_RING_SLOTS);
            if (vk.slot_valid[slot]) {
                vk_harvest_slot(&vk, slot, live_w, live_h, &enc, &ivf, &neon_ns);
            }
        }

        uint64_t rec_end = mono_ns();
        uint64_t first_pts = enc.have_first_pts ? enc.first_pts_ns : rec_start;
        iris_flush_and_close(&enc, &ivf);
        uint32_t nframes = ivf.frames;
        uint64_t nbytes = ivf.bytes;
        ivf_close(&ivf);
        vk_destroy(&vk);

        double wall_s = (double)(rec_end - first_pts) / 1e9;
        printf("{\"ok\":true,\"backend\":\"vulkan\",\"codec\":\"%s\",\"width\":%u,\"height\":%u,"
               "\"frames\":%u,\"bytes\":%llu,\"duration_s\":%.3f,\"avg_fps\":%.2f,"
               "\"avg_mbps\":%.2f,\"neon_avg_ms\":%.3f,\"first_pts_ns\":%llu,\"end_mono_ns\":%llu}\n",
               hevc ? "hevc" : "h264", live_w, live_h, nframes, (unsigned long long)nbytes,
               wall_s, wall_s > 0.0 ? nframes / wall_s : 0.0,
               wall_s > 0.0 ? (nbytes * 8.0 / 1e6) / wall_s : 0.0,
               nframes > 0 ? ((double)neon_ns / 1e6) / nframes : 0.0,
               (unsigned long long)first_pts, (unsigned long long)rec_end);
        fflush(stdout);
    } else if (strcmp(backend, "v4l2") == 0) {
        // ---- Mode 3: Fallback /dev/video99 V4L2 reader + NEON + Iris ----
        int vfd = open(v4l2_dev, O_RDONLY);
        if (vfd < 0) {
            fprintf(stderr, "sf_vr_record: open(%s) failed: %s\n", v4l2_dev, strerror(errno));
            exit_code = 1;
            goto restore_hv;
        }
        struct v4l2_format fmt;
        memset(&fmt, 0, sizeof(fmt));
        fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (ioctl(vfd, VIDIOC_G_FMT, &fmt) < 0) {
            close(vfd);
            exit_code = 1;
            goto restore_hv;
        }
        int vw = (int)fmt.fmt.pix.width;
        int vh = (int)fmt.fmt.pix.height;
        size_t rgb_sz = (size_t)vw * (size_t)vh * 3u;
        uint8_t* rgb = (uint8_t*)malloc(rgb_sz);

        IrisEncoder enc;
        IvfWriter ivf;
        if (!iris_init(&enc, enc_dev, vw, vh, fps, bitrate_bps, hevc) ||
            !ivf_open(&ivf, out_path, hevc, (uint16_t)vw, (uint16_t)vh)) {
            free(rgb);
            close(vfd);
            exit_code = 1;
            goto restore_hv;
        }

        uint64_t rec_start = mono_ns();
        uint64_t dur_ns = duration_s > 0.0 ? (uint64_t)(duration_s * 1e9) : UINT64_MAX;
        uint64_t last_ns = 0;
        uint64_t neon_ns = 0;
        while (!g_stop) {
            if (poll_stdin_quit()) break;
            if (duration_s > 0.0 && (mono_ns() - rec_start) >= dur_ns) break;
            ssize_t n = read(vfd, rgb, rgb_sz);
            if (n != (ssize_t)rgb_sz) continue;
            uint64_t now = mono_ns();
            if (last_ns != 0 && (now - last_ns) + 1500000ULL < period_ns) continue;
            last_ns = now;
            int slot = iris_acquire_out_slot(&enc, &ivf);
            if (slot >= 0) {
                uint8_t* dy = (uint8_t*)enc.out_bufs[slot].ptr;
                uint8_t* duv = dy + (size_t)enc.stride * (size_t)enc.aligned_h;
                uint64_t tn0 = mono_ns();
                rgb24_to_nv12_bt709(rgb, vw, vh, dy, duv, enc.stride);
                neon_ns += (mono_ns() - tn0);
                iris_submit_slot(&enc, slot, now, &ivf);
            }
        }
        uint64_t rec_end = mono_ns();
        uint64_t first_pts = enc.have_first_pts ? enc.first_pts_ns : rec_start;
        iris_flush_and_close(&enc, &ivf);
        uint32_t nframes = ivf.frames;
        uint64_t nbytes = ivf.bytes;
        ivf_close(&ivf);
        free(rgb);
        close(vfd);

        double wall_s = (double)(rec_end - first_pts) / 1e9;
        printf("{\"ok\":true,\"backend\":\"v4l2\",\"codec\":\"%s\",\"width\":%d,\"height\":%d,"
               "\"frames\":%u,\"bytes\":%llu,\"duration_s\":%.3f,\"avg_fps\":%.2f,"
               "\"avg_mbps\":%.2f,\"neon_avg_ms\":%.3f,\"first_pts_ns\":%llu,\"end_mono_ns\":%llu}\n",
               hevc ? "hevc" : "h264", vw, vh, nframes, (unsigned long long)nbytes,
               wall_s, wall_s > 0.0 ? nframes / wall_s : 0.0,
               wall_s > 0.0 ? (nbytes * 8.0 / 1e6) / wall_s : 0.0,
               nframes > 0 ? ((double)neon_ns / 1e6) / nframes : 0.0,
               (unsigned long long)first_pts, (unsigned long long)rec_end);
        fflush(stdout);
    } else {
        fprintf(stderr, "sf_vr_record: unsupported backend '%s'\n", backend);
        exit_code = 2;
    }

restore_hv:
    if (hv && is_headset_view) {
        HV_SetSize(orig_w, orig_h);
        HV_SetMode(orig_mode);
        HV_SetCrop(orig_crop);
    }
    VR_ShutdownInternal();
    dlclose(ovr_lib);
    return exit_code;
}
