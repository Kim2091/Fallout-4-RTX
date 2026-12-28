#pragma once

// The release tag and commit this build reports. cmake/build_stamp.cmake writes
// build_stamp.h on every build (build.bat --release-tag <tag> sets the tag);
// a build without it reports "dev" and "unknown".
#if defined(__has_include)
#if __has_include("build_stamp.h")
#include "build_stamp.h"
#endif
#endif

#ifndef FO4RTX_RELEASE
#define FO4RTX_RELEASE "dev"
#endif
#ifndef FO4RTX_COMMIT
#define FO4RTX_COMMIT "unknown"
#endif
#ifndef FO4RTX_VERSION_NUM
#define FO4RTX_VERSION_NUM 0, 0, 0, 0
#endif

// The name testers see in the reporter's window and the problem notice.
#define FO4RTX_PRODUCT_NAME "FO4 RTX"
#define FO4RTX_PRODUCT_NAME_W L"FO4 RTX"
