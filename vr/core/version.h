#pragma once
// Build version propagation (freestanding & Android Bionic -nostdinc clean).
// Populated by vr/build_vr.sh and vr/hud/build_hud.sh via generated sf_vr_version_gen.h:
//   - GitHub release / tag builds: e.g. "v0.1.0" (SF_VR_IS_RELEASE_BUILD = 1)
//   - Local / dev builds: human-readable timestamp, e.g. "local · Dec 25, 2026 02:05"

#if defined(__has_include)
#  if __has_include("sf_vr_version_gen.h")
#    include "sf_vr_version_gen.h"
#  endif
#endif

#ifndef SF_VR_BUILD_VERSION
#define SF_VR_BUILD_VERSION "local \xC2\xB7 " __DATE__ " " __TIME__
#endif

#ifndef SF_VR_IS_RELEASE_BUILD
#define SF_VR_IS_RELEASE_BUILD 0
#endif
