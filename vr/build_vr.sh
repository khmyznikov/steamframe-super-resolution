#!/usr/bin/env bash
# Build the Steam Frame VR Upscaler (OpenXR + OpenVR + Compositor layers) + native HUD flyout bundle into OUT_DIR.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_DIR="${1:-/tmp/sf-vr-build}"
mkdir -p "$OUT_DIR/spv"

# Resolve app version: explicit SF_VR_VERSION (from GitHub Actions release tag)
# -> git tag push -> human-readable local build timestamp.
if [ -n "${SF_VR_VERSION:-}" ]; then
  SF_VR_RELEASE_BUILD="${SF_VR_RELEASE_BUILD:-1}"
  ESC_VER="$(printf '%s' "$SF_VR_VERSION" | sed 's/\\/\\\\/g; s/"/\\"/g')"
elif [ "${GITHUB_REF_TYPE:-}" = "tag" ] && [ -n "${GITHUB_REF_NAME:-}" ]; then
  SF_VR_VERSION="$GITHUB_REF_NAME"
  SF_VR_RELEASE_BUILD=1
  ESC_VER="$(printf '%s' "$SF_VR_VERSION" | sed 's/\\/\\\\/g; s/"/\\"/g')"
else
  SF_VR_LOCAL_TIMESTAMP="${SF_VR_LOCAL_TIMESTAMP:-$(LC_ALL=C date '+%b %d, %Y %H:%M')}"
  SF_VR_RELEASE_BUILD=0
  ESC_TS="$(printf '%s' "$SF_VR_LOCAL_TIMESTAMP" | sed 's/\\/\\\\/g; s/"/\\"/g')"
  ESC_VER="local \\xC2\\xB7 ${ESC_TS}"
fi
cat > "$OUT_DIR/spv/sf_vr_version_gen.h.tmp" <<EOF
#pragma once
#define SF_VR_BUILD_VERSION "${ESC_VER}"
#define SF_VR_IS_RELEASE_BUILD ${SF_VR_RELEASE_BUILD}
EOF
mv "$OUT_DIR/spv/sf_vr_version_gen.h.tmp" "$OUT_DIR/spv/sf_vr_version_gen.h"

HOST_ARCH="$(uname -m)"
if [ "$HOST_ARCH" = "aarch64" ] || [ "$HOST_ARCH" = "arm64" ]; then
  CC="${CC:-gcc}"
  CXX="${CXX:-g++}"
else
  CC="${CC:-aarch64-linux-gnu-gcc}"
  CXX="${CXX:-aarch64-linux-gnu-g++}"
fi

# Target Snapdragon 8 Gen 3 (SM8650: Cortex-X4 + Cortex-A720 + Cortex-A520) on ARM64:
# - Inline ARMv8.2+ LSE atomics (`ldaddal`, `swpab`, `casal` — eliminates ~204 outlined `__aarch64_*` branch calls)
# - Enable hardware FP16 + DotProd SIMD extensions & Cortex-A720 scheduling
# - IEEE-safe FP flags (`-fno-math-errno -fno-trapping-math`, NEVER `-ffinite-math-only` so `isfinite()` pose/gaze guards hold)
SOC_ARCH_FLAGS=(-fno-math-errno -fno-trapping-math)
if echo '' | "$CC" -march=armv8.2-a+lse+fp16+dotprod -mno-outline-atomics -E - >/dev/null 2>&1; then
  SOC_ARCH_FLAGS=(-march=armv8.2-a+lse+fp16+dotprod -mno-outline-atomics -fno-math-errno -fno-trapping-math)
fi
if echo '' | "$CC" -mtune=cortex-a720 -E - >/dev/null 2>&1; then
  SOC_ARCH_FLAGS+=(-mtune=cortex-a720)
elif echo '' | "$CC" -mtune=cortex-a715 -E - >/dev/null 2>&1; then
  SOC_ARCH_FLAGS+=(-mtune=cortex-a715)
elif echo '' | "$CC" -mtune=cortex-a76 -E - >/dev/null 2>&1; then
  SOC_ARCH_FLAGS+=(-mtune=cortex-a76)
fi

# Expose architecture-neutral Khronos Vulkan headers when cross-compiling on x86_64 without
# polluting target aarch64 glibc system headers with /usr/include.
VK_INC_FLAGS=()
if ! echo '#include <vulkan/vulkan.h>' | "$CC" -E -x c - >/dev/null 2>&1; then
  if [ -d /usr/include/vulkan ]; then
    mkdir -p "$OUT_DIR/.vk_inc"
    ln -sfn /usr/include/vulkan "$OUT_DIR/.vk_inc/vulkan"
    if [ -d /usr/include/vk_video ]; then
      ln -sfn /usr/include/vk_video "$OUT_DIR/.vk_inc/vk_video"
    fi
    VK_INC_FLAGS=(-I"$OUT_DIR/.vk_inc")
  fi
fi

# Provide a link-time libvulkan.so.1 stub when cross-compiling without multiarch libvulkan-dev:arm64.
VK_LIB_FLAGS=(-lvulkan)
if ! echo 'int main(){return 0;}' | "$CC" -x c - -lvulkan -o /dev/null 2>/dev/null; then
  mkdir -p "$OUT_DIR/.vk_stub"
  cat > "$OUT_DIR/.vk_stub/vk_stub.c" <<'EOF'
#define S(n) void n(void) {}
S(vkAllocateCommandBuffers) S(vkAllocateDescriptorSets) S(vkAllocateMemory) S(vkBeginCommandBuffer)
S(vkBindBufferMemory) S(vkBindImageMemory) S(vkCmdBeginRendering) S(vkCmdBeginRenderPass) S(vkCmdBindDescriptorSets)
S(vkCmdBindPipeline) S(vkCmdBlitImage) S(vkCmdClearColorImage) S(vkCmdClearDepthStencilImage) S(vkCmdCopyBufferToImage) S(vkCmdCopyImage)
S(vkCmdCopyImageToBuffer) S(vkCmdDispatch) S(vkCmdDraw) S(vkCmdEndRendering) S(vkCmdEndRenderPass)
S(vkCmdExecuteCommands) S(vkCmdPipelineBarrier) S(vkCmdPipelineBarrier2)
S(vkCmdPushConstants) S(vkCmdResetQueryPool) S(vkCmdSetScissor) S(vkCmdSetViewport) S(vkCmdWriteTimestamp)
S(vkCreateBuffer) S(vkCreateCommandPool) S(vkCreateDescriptorPool) S(vkCreateDescriptorSetLayout)
S(vkCreateDevice) S(vkCreateFence) S(vkCreateFramebuffer) S(vkCreateGraphicsPipelines)
S(vkCreateImage) S(vkCreateImageView) S(vkCreateInstance) S(vkCreatePipelineLayout)
S(vkCreateQueryPool) S(vkCreateRenderPass) S(vkCreateSampler) S(vkCreateSemaphore) S(vkCreateShaderModule)
S(vkDestroyBuffer) S(vkDestroyCommandPool) S(vkDestroyDescriptorPool) S(vkDestroyDescriptorSetLayout)
S(vkDestroyDevice) S(vkDestroyFence) S(vkDestroyFramebuffer) S(vkDestroyImage) S(vkDestroyImageView)
S(vkDestroyInstance) S(vkDestroyPipeline) S(vkDestroyPipelineLayout) S(vkDestroyQueryPool)
S(vkDestroyRenderPass) S(vkDestroySampler) S(vkDestroySemaphore) S(vkDestroyShaderModule)
S(vkDeviceWaitIdle) S(vkEndCommandBuffer) S(vkEnumeratePhysicalDevices) S(vkFreeCommandBuffers) S(vkFreeMemory)
S(vkGetBufferMemoryRequirements) S(vkGetDeviceProcAddr) S(vkGetDeviceQueue) S(vkGetImageMemoryRequirements)
S(vkGetInstanceProcAddr) S(vkGetPhysicalDeviceFeatures2) S(vkGetPhysicalDeviceFormatProperties)
S(vkGetPhysicalDeviceMemoryProperties) S(vkGetPhysicalDeviceProperties) S(vkGetPhysicalDeviceProperties2)
S(vkGetQueryPoolResults) S(vkMapMemory) S(vkQueueSubmit) S(vkQueueSubmit2)
S(vkQueueWaitIdle) S(vkResetCommandBuffer) S(vkResetCommandPool) S(vkResetFences) S(vkUnmapMemory) S(vkUpdateDescriptorSets)
S(vkWaitForFences)
EOF
  "$CC" -shared -fPIC -Wl,-soname,libvulkan.so.1 "$OUT_DIR/.vk_stub/vk_stub.c" -o "$OUT_DIR/.vk_stub/libvulkan.so.1"
  ln -sfn libvulkan.so.1 "$OUT_DIR/.vk_stub/libvulkan.so"
  VK_LIB_FLAGS=(-L"$OUT_DIR/.vk_stub" -lvulkan)
fi

NPU_CFLAGS=""
if [ "${SF_ENABLE_NPU_PROTOTYPE:-0}" = "1" ]; then
  NPU_CFLAGS="-DSF_ENABLE_NPU_PROTOTYPE=1"
  PYTHONPATH="${PYTHONPATH:+$PYTHONPATH:}$REPO_ROOT/drafts/prototypes" python3 -B -m scripts.vr_cdsp_kernel build \
    --output "$OUT_DIR/vr_s2d_u8.bin" >/dev/null
  if [ ! -f "$OUT_DIR/vr_s2d_u8.weights" ] || [ "$(wc -c < "$OUT_DIR/vr_s2d_u8.weights")" -ne 155648 ] || [ "${SF_RESET_DEFAULT_WEIGHTS:-0}" = "1" ]; then
    PYTHONPATH="${PYTHONPATH:+$PYTHONPATH:}$REPO_ROOT/drafts/prototypes" python3 -B -m scripts.vr_cdsp_kernel pack-weights \
      --output "$OUT_DIR/vr_s2d_u8.weights" >/dev/null
  fi
  glslc -fshader-stage=compute -O "$REPO_ROOT/drafts/prototypes/shaders/pack_eye_s2d4_u8.comp"       -o "$OUT_DIR/spv/pack.spv"
  glslc -fshader-stage=compute -O "$REPO_ROOT/drafts/prototypes/shaders/unpack_eye_foveated_u8.comp" -o "$OUT_DIR/spv/unpack.spv"
fi

# 1. Compile Turnip GLSL graphics shaders -> SPIR-V -> C uint32 headers
glslc -fshader-stage=vertex   -O "$REPO_ROOT/vr/shaders/upscale_fullscreen.vert"       -o "$OUT_DIR/spv/upscale_vert.spv"
glslc -fshader-stage=fragment -O "$REPO_ROOT/vr/shaders/upscale_foveated.frag"         -o "$OUT_DIR/spv/upscale_frag.spv"
glslc -fshader-stage=fragment -O "$REPO_ROOT/vr/shaders/sgsr2_convert.frag"            -o "$OUT_DIR/spv/sgsr2_convert.spv"
glslc -fshader-stage=fragment -O "$REPO_ROOT/vr/shaders/sgsr2_upscale.frag"            -o "$OUT_DIR/spv/sgsr2_upscale.spv"
glslc -fshader-stage=fragment -O "$REPO_ROOT/vr/shaders/sgsr2_composite.frag"          -o "$OUT_DIR/spv/sgsr2_composite.spv"
glslc -fshader-stage=fragment -O "$REPO_ROOT/vr/shaders/fsharp_vr_calm.frag"           -o "$OUT_DIR/spv/fsharp_vr_calm.spv"
glslc -fshader-stage=fragment -O "$REPO_ROOT/vr/shaders/fsharp_vr_crisp.frag"          -o "$OUT_DIR/spv/fsharp_vr_crisp.spv"
glslc -fshader-stage=fragment -O "$REPO_ROOT/vr/shaders/fsharp_2d_calm.frag"           -o "$OUT_DIR/spv/fsharp_2d_calm.spv"
glslc -fshader-stage=fragment -O "$REPO_ROOT/vr/shaders/fsharp_2d_crisp.frag"          -o "$OUT_DIR/spv/fsharp_2d_crisp.spv"
glslc -fshader-stage=fragment -O "$REPO_ROOT/vr/shaders/flat_debug_ring.frag"          -o "$OUT_DIR/spv/flat_debug_ring.spv"
glslc -fshader-stage=vertex   -O "$REPO_ROOT/vr/shaders/fsharp_test.vert"              -o "$OUT_DIR/spv/fsharp_test_vert.spv"
glslc -fshader-stage=vertex   -O "$REPO_ROOT/vr/shaders/fsharp_2d_test.vert"           -o "$OUT_DIR/spv/fsharp_2d_test_vert.spv"

python3 -B - "$OUT_DIR/spv" <<'PY'
import struct, sys
from pathlib import Path

spv_dir = Path(sys.argv[1])
items = [
    ("upscale_vert.spv",    "upscale_fullscreen_vert_spv.h",  "kUpscaleVertSpv"),
    ("upscale_frag.spv",    "upscale_foveated_frag_spv.h",    "kUpscaleFragSpv"),
    ("sgsr2_convert.spv",   "sgsr2_convert_frag_spv.h",       "kSgsr2ConvertSpv"),
    ("sgsr2_upscale.spv",   "sgsr2_upscale_frag_spv.h",       "kSgsr2UpscaleSpv"),
    ("sgsr2_composite.spv", "sgsr2_composite_frag_spv.h",     "kSgsr2CompositeSpv"),
    ("fsharp_vr_calm.spv",   "fsharp_vr_calm_spv.h",           "kFsharpVrCalmSpv"),
    ("fsharp_vr_crisp.spv",  "fsharp_vr_crisp_spv.h",          "kFsharpVrCrispSpv"),
    ("fsharp_2d_calm.spv",   "fsharp_2d_calm_spv.h",           "kFsharp2dCalmSpv"),
    ("fsharp_2d_crisp.spv",  "fsharp_2d_crisp_spv.h",          "kFsharp2dCrispSpv"),
    ("flat_debug_ring.spv",  "flat_debug_ring_frag_spv.h",     "kFlatDebugRingFragSpv"),
]
if (spv_dir / "pack.spv").is_file() and (spv_dir / "unpack.spv").is_file():
    items += [
        ("pack.spv",   "pack_eye_s2d4_u8_spv.h",        "kPackEyeSpv"),
        ("unpack.spv", "unpack_eye_foveated_u8_spv.h",  "kUnpackEyeSpv"),
    ]
for spv_name, hdr_name, sym in items:
    raw = (spv_dir / spv_name).read_bytes()
    words = struct.unpack(f"<{len(raw)//4}I", raw)
    body = ", ".join(f"0x{w:08x}u" for w in words)
    (spv_dir / hdr_name).write_text(f"#pragma once\n#include <stdint.h>\nstatic const uint32_t {sym}[] = {{{body}}};\n", encoding="utf-8")
PY

# 2. Compile Host SteamOS (glibc) OpenXR API layer shared library + manifest
#    Link with `-Wl,-z,nodelete` so `xrDestroyInstance` unloading the API layer cannot unmap `gOxrSharedGaze`
#    while `VK_LAYER_SF_vr_scene_vrs` continues rendering in the same process.
"$CXX" -std=c++17 -O3 "${SOC_ARCH_FLAGS[@]}" -fPIC -shared -Wl,-z,nodelete -fvisibility=hidden -fno-exceptions -fno-rtti $NPU_CFLAGS \
  "${VK_INC_FLAGS[@]}" -I"$OUT_DIR/spv" -I"$REPO_ROOT/vr/include" -I"$REPO_ROOT/vr" \
  "$REPO_ROOT/vr/openxr_layer/sf_vr_openxr_layer.cpp" \
  "${VK_LIB_FLAGS[@]}" -lpthread -o "$OUT_DIR/libXrApiLayer_SF_vr_upscale.so"
cp "$REPO_ROOT/vr/openxr_layer/XrApiLayer_SF_vr_upscale.json" "$OUT_DIR/XrApiLayer_SF_vr_upscale.json"

# 3b. Compile freestanding Host/Proton OpenVR Vulkan interceptor (zero libstdc++ / zero link-time libvulkan
#     so pressure-vessel / SteamLinuxRuntime_4-arm64 loads it cleanly without container ABI clashes)
"$CC" -x c++ -std=c++17 -O3 "${SOC_ARCH_FLAGS[@]}" -fPIC -shared -Wl,-z,nodelete -fvisibility=hidden -fno-exceptions -fno-rtti -fno-threadsafe-statics \
  "${VK_INC_FLAGS[@]}" -I"$OUT_DIR/spv" -I"$REPO_ROOT/vr/include" -I"$REPO_ROOT/vr" \
  "$REPO_ROOT/vr/openvr_shim/sf_vr_openvr_upscale.cpp" \
  -ldl -lpthread -lm -o "$OUT_DIR/libsf_vr_openvr_upscale.so"

# 3c. Compile freestanding Adreno GMEM Tile MSRTSS Vulkan layer (zero libstdc++ / zero link-time libvulkan)
"$CC" -x c++ -std=c++17 -O3 "${SOC_ARCH_FLAGS[@]}" -fPIC -shared -fvisibility=hidden -fno-exceptions -fno-rtti -fno-threadsafe-statics \
  "${VK_INC_FLAGS[@]}" -I"$REPO_ROOT/vr/include" -I"$REPO_ROOT/vr" \
  "$REPO_ROOT/vr/vulkan_layer/sf_vr_msrtss_layer.cpp" \
  -lpthread -o "$OUT_DIR/libVkLayer_SF_vr_msrtss.so"
cp "$REPO_ROOT/vr/vulkan_layer/VkLayer_SF_vr_msrtss.json" "$OUT_DIR/VkLayer_SF_vr_msrtss.json"

# 3d. Compile Phase 4 freestanding Compositor-Fused Calm SGSRv1 + Ridge FXAA Vulkan layer
"$CC" -x c++ -std=c++17 -O3 "${SOC_ARCH_FLAGS[@]}" -fPIC -shared -fvisibility=hidden -fno-exceptions -fno-rtti -fno-threadsafe-statics \
  "${VK_INC_FLAGS[@]}" -I"$OUT_DIR/spv" -I"$REPO_ROOT/vr/include" -I"$REPO_ROOT/vr" \
  "$REPO_ROOT/vr/vulkan_layer/sf_vr_compositor_layer.cpp" \
  -lpthread -lm -o "$OUT_DIR/libVkLayer_SF_vr_compositor.so"
cp "$REPO_ROOT/vr/vulkan_layer/VkLayer_SF_vr_compositor.json" "$OUT_DIR/VkLayer_SF_vr_compositor.json"

# 3e. Compile freestanding SteamVR Theater & Stereo VR Scene Eye-Tracked Attachment VRS Vulkan layer
"$CC" -x c++ -std=c++17 -O3 "${SOC_ARCH_FLAGS[@]}" -fPIC -shared -fvisibility=hidden -fno-exceptions -fno-rtti -fno-threadsafe-statics \
  "${VK_INC_FLAGS[@]}" -I"$OUT_DIR/spv" -I"$REPO_ROOT/vr/include" -I"$REPO_ROOT/vr" \
  "$REPO_ROOT/vr/vulkan_layer/sf_vr_flat_vrs_layer.cpp" \
  -lpthread -lm -o "$OUT_DIR/libVkLayer_SF_vr_flat_vrs.so"
cp "$REPO_ROOT/vr/vulkan_layer/VkLayer_SF_vr_flat_vrs.json" "$OUT_DIR/VkLayer_SF_vr_flat_vrs.json"
cp "$REPO_ROOT/vr/vulkan_layer/VkLayer_SF_vr_scene_vrs.json" "$OUT_DIR/VkLayer_SF_vr_scene_vrs.json"

# 4. Compile Lepton Android Bionic (arm64-v8a) OpenXR API layer (against Lepton rootfs on-device,
#    or exact Bionic ELF64 versioned stubs when building release bundles in CI)
LEPTON_ROOTFS="${LEPTON_ROOTFS:-$HOME/.local/share/Steam/steamapps/common/Lepton/images/rootfs}"
LEPTON_BIONIC_LIB="$LEPTON_ROOTFS/system/apex/com.android.runtime/lib64/bionic"
LEPTON_SYS_LIB="$LEPTON_ROOTFS/system/lib64"
if command -v clang++ >/dev/null 2>&1 && command -v ld.lld >/dev/null 2>&1; then
  mkdir -p "$OUT_DIR/android/.vk_inc"
  CLANG_RES_INC="$(clang++ -print-resource-dir)/include"
  if [ -d /usr/include/vulkan ]; then
    ln -sfn /usr/include/vulkan "$OUT_DIR/android/.vk_inc/vulkan"
  fi
  if [ -d /usr/include/vk_video ]; then
    ln -sfn /usr/include/vk_video "$OUT_DIR/android/.vk_inc/vk_video"
  fi
  BIONIC_TUNE_FLAGS=()
  if echo '' | clang++ --target=aarch64-linux-android29 -mtune=cortex-a720 -E - >/dev/null 2>&1; then
    BIONIC_TUNE_FLAGS=(-mtune=cortex-a720)
  fi
  clang++ --target=aarch64-linux-android29 -march=armv8.2-a+lse+fp16+dotprod "${BIONIC_TUNE_FLAGS[@]}" \
    -mno-outline-atomics -fno-math-errno -fno-trapping-math -std=c++17 -O3 -fPIC -fvisibility=hidden \
    -ffreestanding -fno-exceptions -fno-rtti -fno-stack-protector -DSF_ANDROID_BIONIC=1 $NPU_CFLAGS \
    -nostdinc -isystem "$CLANG_RES_INC" -I"$OUT_DIR/android/.vk_inc" -I"$OUT_DIR/spv" -I"$REPO_ROOT/vr/include" -I"$REPO_ROOT/vr" \
    -c "$REPO_ROOT/vr/openxr_layer/sf_vr_openxr_layer.cpp" \
    -o "$OUT_DIR/android/sf_vr_openxr_layer.o"
  rm -rf "$OUT_DIR/android/.vk_inc"

  if [ -f "$LEPTON_BIONIC_LIB/libc.so" ]; then
    ld.lld -shared --no-undefined -soname libXrApiLayer_SF_vr_upscale.so \
      "$OUT_DIR/android/sf_vr_openxr_layer.o" \
      "$LEPTON_BIONIC_LIB/libc.so" \
      "$LEPTON_BIONIC_LIB/libdl.so" \
      "$LEPTON_SYS_LIB/liblog.so" \
      "$LEPTON_SYS_LIB/libvulkan.so" \
      -o "$OUT_DIR/android/libXrApiLayer_SF_vr_upscale.so"
  else
    STUB_DIR="$OUT_DIR/android/.bionic_stubs"
    mkdir -p "$STUB_DIR"
    cat > "$STUB_DIR/libc.c" <<'EOF'
#define S(n) void n(void) {}
S(atoi) S(clock_gettime) S(close) S(connect) S(dup) S(getenv) S(lseek) S(memcpy) S(memset) S(mmap) S(munmap)
S(open) S(read) S(recv) S(recvmsg) S(rename) S(send) S(setsockopt) S(snprintf)
S(socket) S(strcmp) S(strlen) S(strncmp) S(strncpy) S(strstr) S(unlink) S(write)
EOF
    printf 'LIBC {\n  global: *;\n};\n' > "$STUB_DIR/libc.map"
    clang --target=aarch64-linux-android29 -nostdlib -fno-builtin -fPIC -c "$STUB_DIR/libc.c" -o "$STUB_DIR/libc.o"
    ld.lld -shared -soname libc.so --version-script="$STUB_DIR/libc.map" "$STUB_DIR/libc.o" -o "$STUB_DIR/libc.so"

    cat > "$STUB_DIR/libdl.c" <<'EOF'
void dlopen(void) {} void dlsym(void) {} void dlclose(void) {} void dlerror(void) {}
EOF
    clang --target=aarch64-linux-android29 -nostdlib -fPIC -c "$STUB_DIR/libdl.c" -o "$STUB_DIR/libdl.o"
    ld.lld -shared -soname libdl.so --version-script="$STUB_DIR/libc.map" "$STUB_DIR/libdl.o" -o "$STUB_DIR/libdl.so"

    echo 'void __android_log_print(void) {}' > "$STUB_DIR/liblog.c"
    printf 'LIBLOG {\n  global: __android_log_print;\n};\n' > "$STUB_DIR/liblog.map"
    clang --target=aarch64-linux-android29 -nostdlib -fPIC -c "$STUB_DIR/liblog.c" -o "$STUB_DIR/liblog.o"
    ld.lld -shared -soname liblog.so --version-script="$STUB_DIR/liblog.map" "$STUB_DIR/liblog.o" -o "$STUB_DIR/liblog.so"

    cat > "$STUB_DIR/libvulkan.c" <<'EOF'
#define S(n) void n(void) {}
S(vkAllocateCommandBuffers) S(vkAllocateDescriptorSets) S(vkAllocateMemory) S(vkBeginCommandBuffer)
S(vkBindBufferMemory) S(vkBindImageMemory) S(vkCmdBeginRenderPass) S(vkCmdBindDescriptorSets)
S(vkCmdBindPipeline) S(vkCmdCopyImage) S(vkCmdDispatch) S(vkCmdDraw) S(vkCmdEndRenderPass)
S(vkCmdPipelineBarrier) S(vkCmdPushConstants) S(vkCmdResetQueryPool) S(vkCmdSetScissor)
S(vkCmdSetViewport) S(vkCmdWriteTimestamp) S(vkCreateBuffer) S(vkCreateCommandPool)
S(vkCreateDescriptorPool) S(vkCreateDescriptorSetLayout) S(vkCreateDevice) S(vkCreateFence)
S(vkCreateFramebuffer) S(vkCreateGraphicsPipelines) S(vkCreateImage) S(vkCreateImageView)
S(vkCreateInstance) S(vkCreatePipelineLayout) S(vkCreateQueryPool) S(vkCreateRenderPass)
S(vkCreateSampler) S(vkCreateSemaphore) S(vkCreateShaderModule) S(vkDestroyBuffer)
S(vkDestroyCommandPool) S(vkDestroyDescriptorPool) S(vkDestroyDescriptorSetLayout) S(vkDestroyDevice)
S(vkDestroyFence) S(vkDestroyFramebuffer) S(vkDestroyImage) S(vkDestroyImageView) S(vkDestroyInstance)
S(vkDestroyPipeline) S(vkDestroyPipelineLayout) S(vkDestroyQueryPool) S(vkDestroyRenderPass)
S(vkDestroySampler) S(vkDestroySemaphore) S(vkDestroyShaderModule) S(vkDeviceWaitIdle)
S(vkEndCommandBuffer) S(vkEnumeratePhysicalDevices) S(vkFreeMemory) S(vkGetBufferMemoryRequirements)
S(vkGetDeviceProcAddr) S(vkGetDeviceQueue) S(vkGetImageMemoryRequirements)
S(vkGetPhysicalDeviceMemoryProperties) S(vkGetPhysicalDeviceProperties) S(vkGetQueryPoolResults)
S(vkQueueSubmit) S(vkQueueWaitIdle) S(vkResetCommandBuffer) S(vkResetFences) S(vkUpdateDescriptorSets)
S(vkWaitForFences)
EOF
    clang --target=aarch64-linux-android29 -nostdlib -fPIC -c "$STUB_DIR/libvulkan.c" -o "$STUB_DIR/libvulkan.o"
    ld.lld -shared -soname libvulkan.so "$STUB_DIR/libvulkan.o" -o "$STUB_DIR/libvulkan.so"

    ld.lld -shared --no-undefined -soname libXrApiLayer_SF_vr_upscale.so \
      "$OUT_DIR/android/sf_vr_openxr_layer.o" \
      "$STUB_DIR/libc.so" \
      "$STUB_DIR/libdl.so" \
      "$STUB_DIR/liblog.so" \
      "$STUB_DIR/libvulkan.so" \
      -o "$OUT_DIR/android/libXrApiLayer_SF_vr_upscale.so"
    rm -rf "$STUB_DIR"
  fi
  rm -f "$OUT_DIR/android/sf_vr_openxr_layer.o"
fi

# 5. Compile end-to-end stereo VR benchmark & conformance binaries
"$CXX" -std=c++17 -O3 \
  "${VK_INC_FLAGS[@]}" -I"$REPO_ROOT/vr/include" -I"$REPO_ROOT/vr" \
  "$REPO_ROOT/vr/tests/vr_end_to_end_bench.cpp" \
  "${VK_LIB_FLAGS[@]}" -ldl -lpthread -o "$OUT_DIR/vr_end_to_end_bench"

"$CXX" -std=c++17 -O2 -fPIC -shared -fvisibility=hidden -DBUILD_MOCK_VRCLIENT=1 \
  "${VK_INC_FLAGS[@]}" -I"$REPO_ROOT/vr/include" -I"$REPO_ROOT/vr" \
  "$REPO_ROOT/vr/tests/openvr_shim_test.cpp" \
  -o "$OUT_DIR/libmock_vrclient.so"
"$CXX" -std=c++17 -O2 \
  "${VK_INC_FLAGS[@]}" -I"$REPO_ROOT/vr/include" -I"$REPO_ROOT/vr" \
  "$REPO_ROOT/vr/tests/openvr_shim_test.cpp" \
  "${VK_LIB_FLAGS[@]}" -ldl -lpthread -o "$OUT_DIR/openvr_shim_test"

"$CXX" -std=c++17 -O2 \
  "${VK_INC_FLAGS[@]}" -I"$REPO_ROOT/vr/include" -I"$REPO_ROOT/vr" \
  "$REPO_ROOT/vr/tests/msrtss_layer_test.cpp" \
  -ldl -lpthread -o "$OUT_DIR/msrtss_layer_test"

"$CXX" -std=c++17 -O2 \
  "${VK_INC_FLAGS[@]}" -I"$REPO_ROOT/vr/include" -I"$REPO_ROOT/vr" \
  "$REPO_ROOT/vr/tests/compositor_layer_test.cpp" \
  "${VK_LIB_FLAGS[@]}" -ldl -lpthread -o "$OUT_DIR/compositor_layer_test"

"$CXX" -std=c++17 -O2 \
  -I"$REPO_ROOT/vr/include" -I"$REPO_ROOT/vr" \
  "$REPO_ROOT/vr/tests/flat_core_test.cpp" \
  -pthread -lm -o "$OUT_DIR/flat_core_test"

"$CXX" -std=c++17 -O2 \
  "${VK_INC_FLAGS[@]}" -I"$REPO_ROOT/vr/include" -I"$REPO_ROOT/vr" \
  "$REPO_ROOT/vr/tests/flat_vrs_layer_test.cpp" \
  "${VK_LIB_FLAGS[@]}" -lpthread -lm -o "$OUT_DIR/flat_vrs_layer_test"

# 6. Native SteamVR dashboard flyout (sf_vr_hud; C++17 + OpenVR overlay + Vulkan) -> $OUT_DIR/hud
if [ "${SF_VR_BUILD_HUD:-1}" = "1" ]; then
  HUD_VK_INC=""
  if [ -d "$OUT_DIR/.vk_inc" ]; then HUD_VK_INC="$OUT_DIR/.vk_inc"; fi
  CXX="$CXX" LDFLAGS="${HUD_LDFLAGS:-${LDFLAGS:-}}" VULKAN_INCLUDE="$HUD_VK_INC" \
    SF_VR_VERSION="${SF_VR_VERSION:-}" \
    SF_VR_LOCAL_TIMESTAMP="${SF_VR_LOCAL_TIMESTAMP:-}" \
    SF_VR_RELEASE_BUILD="${SF_VR_RELEASE_BUILD:-0}" \
    bash "$REPO_ROOT/vr/hud/build_hud.sh" "$OUT_DIR/hud"
fi

# 7. Zero-overhead VR mirror hardware recorder (CPU 0-1 NEON + EGL-PBO + Qualcomm Iris V4L2 M2M)
"$CC" -std=c11 -O3 "${SOC_ARCH_FLAGS[@]}" -Wall -Wextra "${VK_INC_FLAGS[@]}" \
  "$REPO_ROOT/vr/tools/sf_vr_record.c" \
  -ldl -lpthread -o "$OUT_DIR/sf_vr_record"

rm -rf "$OUT_DIR/.vk_stub" "$OUT_DIR/.vk_inc"
echo "Built VR bundle in $OUT_DIR"
