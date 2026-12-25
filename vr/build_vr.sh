#!/usr/bin/env bash
# Build the Steam Frame VR Upscaler (OpenXR + OpenVR + Compositor layers) + native HUD flyout bundle into OUT_DIR.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_DIR="${1:-/tmp/sf-vr-build}"
mkdir -p "$OUT_DIR/spv"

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
glslc -fshader-stage=vertex   -O "$REPO_ROOT/vr/shaders/fsharp_test.vert"              -o "$OUT_DIR/spv/fsharp_test_vert.spv"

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
    ("fsharp_vr_calm.spv",  "fsharp_vr_calm_spv.h",           "kFsharpVrCalmSpv"),
    ("fsharp_vr_crisp.spv", "fsharp_vr_crisp_spv.h",          "kFsharpVrCrispSpv"),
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
g++ -std=c++17 -O3 -fPIC -shared -fvisibility=hidden -fno-exceptions -fno-rtti $NPU_CFLAGS \
  -I"$OUT_DIR/spv" -I"$REPO_ROOT/vr/include" -I"$REPO_ROOT/vr" \
  "$REPO_ROOT/vr/openxr_layer/sf_vr_openxr_layer.cpp" \
  -lvulkan -lpthread -o "$OUT_DIR/libXrApiLayer_SF_vr_upscale.so"
cp "$REPO_ROOT/vr/openxr_layer/XrApiLayer_SF_vr_upscale.json" "$OUT_DIR/XrApiLayer_SF_vr_upscale.json"

# 3b. Compile freestanding Host/Proton OpenVR Vulkan interceptor (zero libstdc++ / zero link-time libvulkan
#     so pressure-vessel / SteamLinuxRuntime_4-arm64 loads it cleanly without container ABI clashes)
gcc -x c++ -std=c++17 -O3 -fPIC -shared -fvisibility=hidden -fno-exceptions -fno-rtti -fno-threadsafe-statics \
  -I"$OUT_DIR/spv" -I"$REPO_ROOT/vr/include" -I"$REPO_ROOT/vr" \
  "$REPO_ROOT/vr/openvr_shim/sf_vr_openvr_upscale.cpp" \
  -ldl -lpthread -lm -o "$OUT_DIR/libsf_vr_openvr_upscale.so"

# 3c. Compile freestanding Adreno GMEM Tile MSRTSS Vulkan layer (zero libstdc++ / zero link-time libvulkan)
gcc -x c++ -std=c++17 -O3 -fPIC -shared -fvisibility=hidden -fno-exceptions -fno-rtti -fno-threadsafe-statics \
  -I"$REPO_ROOT/vr/include" -I"$REPO_ROOT/vr" \
  "$REPO_ROOT/vr/vulkan_layer/sf_vr_msrtss_layer.cpp" \
  -lpthread -o "$OUT_DIR/libVkLayer_SF_vr_msrtss.so"
cp "$REPO_ROOT/vr/vulkan_layer/VkLayer_SF_vr_msrtss.json" "$OUT_DIR/VkLayer_SF_vr_msrtss.json"

# 3d. Compile Phase 4 freestanding Compositor-Fused Calm SGSRv1 + Ridge FXAA Vulkan layer
gcc -x c++ -std=c++17 -O3 -fPIC -shared -fvisibility=hidden -fno-exceptions -fno-rtti -fno-threadsafe-statics \
  -I"$OUT_DIR/spv" -I"$REPO_ROOT/vr/include" -I"$REPO_ROOT/vr" \
  "$REPO_ROOT/vr/vulkan_layer/sf_vr_compositor_layer.cpp" \
  -lpthread -lm -o "$OUT_DIR/libVkLayer_SF_vr_compositor.so"
cp "$REPO_ROOT/vr/vulkan_layer/VkLayer_SF_vr_compositor.json" "$OUT_DIR/VkLayer_SF_vr_compositor.json"

# 4. Compile Lepton Android Bionic (arm64-v8a) OpenXR API layer when Lepton rootfs is present
LEPTON_ROOTFS="${LEPTON_ROOTFS:-$HOME/.local/share/Steam/steamapps/common/Lepton/images/rootfs}"
LEPTON_BIONIC_LIB="$LEPTON_ROOTFS/system/apex/com.android.runtime/lib64/bionic"
LEPTON_SYS_LIB="$LEPTON_ROOTFS/system/lib64"
if [ -f "$LEPTON_BIONIC_LIB/libc.so" ] && command -v clang++ >/dev/null 2>&1 && command -v ld.lld >/dev/null 2>&1; then
  mkdir -p "$OUT_DIR/android"
  CLANG_RES_INC="$(clang++ -print-resource-dir)/include"
  clang++ --target=aarch64-linux-android29 -march=armv8.2-a -mno-outline-atomics -std=c++17 -O3 -fPIC -fvisibility=hidden \
    -fno-exceptions -fno-rtti -fno-stack-protector -DSF_ANDROID_BIONIC=1 $NPU_CFLAGS \
    -nostdinc -isystem "$CLANG_RES_INC" -I/usr/include -I"$OUT_DIR/spv" -I"$REPO_ROOT/vr/include" -I"$REPO_ROOT/vr" \
    -c "$REPO_ROOT/vr/openxr_layer/sf_vr_openxr_layer.cpp" \
    -o "$OUT_DIR/android/sf_vr_openxr_layer.o"
  ld.lld -shared --no-undefined -soname libXrApiLayer_SF_vr_upscale.so \
    "$OUT_DIR/android/sf_vr_openxr_layer.o" \
    "$LEPTON_BIONIC_LIB/libc.so" \
    "$LEPTON_BIONIC_LIB/libdl.so" \
    "$LEPTON_SYS_LIB/liblog.so" \
    "$LEPTON_SYS_LIB/libvulkan.so" \
    -o "$OUT_DIR/android/libXrApiLayer_SF_vr_upscale.so"
  rm -f "$OUT_DIR/android/sf_vr_openxr_layer.o"
fi

# 5. Compile end-to-end stereo VR benchmark & conformance binaries
g++ -std=c++17 -O3 \
  -I"$REPO_ROOT/vr/include" -I"$REPO_ROOT/vr" \
  "$REPO_ROOT/vr/tests/vr_end_to_end_bench.cpp" \
  -lvulkan -ldl -lpthread -o "$OUT_DIR/vr_end_to_end_bench"

g++ -std=c++17 -O2 -fPIC -shared -fvisibility=hidden -DBUILD_MOCK_VRCLIENT=1 \
  -I"$REPO_ROOT/vr/include" -I"$REPO_ROOT/vr" \
  "$REPO_ROOT/vr/tests/openvr_shim_test.cpp" \
  -o "$OUT_DIR/libmock_vrclient.so"
g++ -std=c++17 -O2 \
  -I"$REPO_ROOT/vr/include" -I"$REPO_ROOT/vr" \
  "$REPO_ROOT/vr/tests/openvr_shim_test.cpp" \
  -lvulkan -ldl -lpthread -o "$OUT_DIR/openvr_shim_test"

g++ -std=c++17 -O2 \
  -I"$REPO_ROOT/vr/include" -I"$REPO_ROOT/vr" \
  "$REPO_ROOT/vr/tests/msrtss_layer_test.cpp" \
  -ldl -lpthread -o "$OUT_DIR/msrtss_layer_test"

g++ -std=c++17 -O2 \
  -I"$REPO_ROOT/vr/include" -I"$REPO_ROOT/vr" \
  "$REPO_ROOT/vr/tests/compositor_layer_test.cpp" \
  -lvulkan -ldl -lpthread -o "$OUT_DIR/compositor_layer_test"

# 6. Native SteamVR dashboard flyout (sf_vr_hud; C++17 + OpenVR overlay + Vulkan) -> $OUT_DIR/hud
if [ "${SF_VR_BUILD_HUD:-1}" = "1" ]; then
  bash "$REPO_ROOT/vr/hud/build_hud.sh" "$OUT_DIR/hud"
fi

# 7. Zero-overhead VR mirror hardware recorder (CPU 0-1 NEON + Vulkan + Qualcomm Iris V4L2 M2M)
gcc -std=c11 -O3 -Wall -Wextra \
  "$REPO_ROOT/vr/tools/sf_vr_record.c" \
  -ldl -lpthread -o "$OUT_DIR/sf_vr_record"

echo "Built VR bundle in $OUT_DIR"
