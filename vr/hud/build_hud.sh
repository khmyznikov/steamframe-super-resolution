#!/usr/bin/env bash
# Build the native Steam Frame VR HUD flyout (sf_vr_hud), its unit tests and the mock OpenVR runtime.
#
#   vr/hud/build_hud.sh [OUT_DIR]          # default: $OUT_DIR or /tmp/sf-vr-build/hud
#   vr/hud/build_hud.sh [OUT_DIR] --test   # also run unit + headless + mock-runtime integration tests
#
# Requirements: C++17 compiler (g++/clang++), glslc, Vulkan headers (vulkan/vulkan.h). libvulkan is loaded
# with dlopen at runtime, and libopenvr_api.so is dlopen'ed from /opt/steamvr on the device.
# Env overrides: CXX, GLSLC, CXXFLAGS, LDFLAGS (e.g. "-static-libstdc++ -static-libgcc" when cross-building on a
# newer distro for the headset), VULKAN_INCLUDE (dir containing vulkan/vulkan.h), OPENVR_SDK_INCLUDE
# (optional OpenVR SDK headers/ dir: enables the compile-time ABI cross-check of openvr_min.h).
set -euo pipefail

HUD_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$HUD_DIR/../.." && pwd)"
RUN_TESTS=0
OUT_ARG=""
for arg in "$@"; do
  case "$arg" in
    --test) RUN_TESTS=1 ;;
    *) OUT_ARG="$arg" ;;
  esac
done
OUT_DIR="${OUT_ARG:-${OUT_DIR:-/tmp/sf-vr-build/hud}}"
CXX="${CXX:-g++}"
GLSLC="${GLSLC:-glslc}"
if [ -z "${CXXFLAGS:-}" ]; then
  CXXFLAGS="-O3 -fno-math-errno -fno-trapping-math"
  if echo '' | "$CXX" -march=armv8.2-a+lse+fp16+dotprod -mno-outline-atomics -E - >/dev/null 2>&1; then
    CXXFLAGS="$CXXFLAGS -march=armv8.2-a+lse+fp16+dotprod -mno-outline-atomics"
    if echo '' | "$CXX" -mtune=cortex-a720 -E - >/dev/null 2>&1; then
      CXXFLAGS="$CXXFLAGS -mtune=cortex-a720"
    elif echo '' | "$CXX" -mtune=cortex-a715 -E - >/dev/null 2>&1; then
      CXXFLAGS="$CXXFLAGS -mtune=cortex-a715"
    fi
  fi
fi
GEN="$OUT_DIR/gen"
OBJ="$OUT_DIR/obj"
mkdir -p "$GEN" "$OBJ"

# 0. Resolve app version: explicit SF_VR_VERSION (from GitHub Actions release tag)
#    -> git tag push -> human-readable local build timestamp.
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
cat > "$GEN/sf_vr_version_gen.h.tmp" <<EOF
#pragma once
#define SF_VR_BUILD_VERSION "${ESC_VER}"
#define SF_VR_IS_RELEASE_BUILD ${SF_VR_RELEASE_BUILD}
EOF
mv "$GEN/sf_vr_version_gen.h.tmp" "$GEN/sf_vr_version_gen.h"

# 1. GLSL -> SPIR-V -> C uint32 headers (coreutils od; no Python needed)
spv_header() {
  local spv="$1" sym="$2" out="$3"
  local first
  first="$(od -An -N4 -tx4 "$spv" | tr -d ' \n')"
  if [ "$first" != "07230203" ]; then
    echo "build_hud: $spv is not little-endian SPIR-V (magic $first)" >&2
    exit 1
  fi
  {
    echo "#pragma once"
    echo "#include <stdint.h>"
    echo "static const uint32_t ${sym}[] = {"
    od -An -v -tx4 "$spv" | sed -E 's/[[:space:]]*([0-9a-f]{8})/0x\1u,/g'
    echo "};"
  } > "$out.tmp"
  mv "$out.tmp" "$out"
}
"$GLSLC" -fshader-stage=vertex -O "$HUD_DIR/shaders/hud_ui.vert" -o "$GEN/hud_ui_vert.spv"
"$GLSLC" -fshader-stage=fragment -O "$HUD_DIR/shaders/hud_ui.frag" -o "$GEN/hud_ui_frag.spv"
spv_header "$GEN/hud_ui_vert.spv" kHudUiVertSpv "$GEN/hud_ui_vert_spv.h"
spv_header "$GEN/hud_ui_frag.spv" kHudUiFragSpv "$GEN/hud_ui_frag_spv.h"

# 2. Compile the HUD core once, then link the binary and the tests
INCLUDES=(-I"$GEN" -I"$REPO_ROOT/vr/include" -I"$REPO_ROOT/vr" -I"$REPO_ROOT/vr/engines/source" -I"$REPO_ROOT/vr/engines/unity" -I"$HUD_DIR/src")
if [ -n "${VULKAN_INCLUDE:-}" ]; then INCLUDES+=(-I"$VULKAN_INCLUDE"); fi
FLAGS=(-std=c++17 $CXXFLAGS -Wall -Wextra -Wno-missing-field-initializers -fno-strict-aliasing -pthread "${INCLUDES[@]}")
CORE=(json util model bugreport steam_cdp vk_loader font draw renderer ui theater_session updater hud_app vr_runtime)
pids=()
for src in "${CORE[@]}" main; do
  "$CXX" "${FLAGS[@]}" -c "$HUD_DIR/src/$src.cpp" -o "$OBJ/$src.o" &
  pids+=($!)
done
"$CXX" "${FLAGS[@]}" -c "$REPO_ROOT/vr/engines/source/source_boost.cpp" -o "$OBJ/source_boost.o" &
pids+=($!)
"$CXX" "${FLAGS[@]}" -c "$REPO_ROOT/vr/engines/unity/beatsaber_settings.cpp" -o "$OBJ/beatsaber_settings.o" &
pids+=($!)
"$CXX" "${FLAGS[@]}" -c "$HUD_DIR/tests/test_hud.cpp" -o "$OBJ/test_hud.o" &
pids+=($!)
for pid in "${pids[@]}"; do wait "$pid"; done
CORE_OBJS=("$OBJ/source_boost.o" "$OBJ/beatsaber_settings.o")
for src in "${CORE[@]}"; do CORE_OBJS+=("$OBJ/$src.o"); done

"$CXX" "${FLAGS[@]}" "$OBJ/main.o" "${CORE_OBJS[@]}" ${LDFLAGS:-} -ldl -o "$OUT_DIR/sf_vr_hud"
"$CXX" "${FLAGS[@]}" "$OBJ/test_hud.o" "${CORE_OBJS[@]}" ${LDFLAGS:-} -ldl -o "$OUT_DIR/sf_vr_hud_tests"
"$CXX" -std=c++17 $CXXFLAGS -Wall -Wextra -fPIC -shared -fvisibility=hidden -I"$REPO_ROOT/vr/include" \
  "$HUD_DIR/tests/mock_openvr.cpp" -o "$OUT_DIR/libopenvr_api_mock.so"

# 3. Optional ABI cross-check against Valve's real OpenVR SDK headers
if [ -n "${OPENVR_SDK_INCLUDE:-}" ]; then
  "$CXX" -std=c++17 -w -I"$REPO_ROOT/vr/include" -I"$OPENVR_SDK_INCLUDE" "$HUD_DIR/tests/abi_check.cpp" -o "$OUT_DIR/openvr_abi_check"
  "$OUT_DIR/openvr_abi_check"
fi

echo "Built sf_vr_hud in $OUT_DIR"

if [ "$RUN_TESTS" = "1" ]; then
  bash "$HUD_DIR/tests/run_tests.sh" "$OUT_DIR"
fi
