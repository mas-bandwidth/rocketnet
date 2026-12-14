#pragma once

#ifndef ROCKETNET_PROXY_WASM_WASMPLATFORM_H
#define ROCKETNET_PROXY_WASM_WASMPLATFORM_H

#include "rocketnet_internal.h"

// The SDK defaults unknown platforms to Linux. Emscripten's libc supports
// the SDK's portable POSIX layer but lacks the Linux-only socket extensions.
// Select the SDK's portable POSIX platform branch without spoofing OS macros.
#undef ROCKETNET_PLATFORM
#define ROCKETNET_PLATFORM ROCKETNET_PLATFORM_BSD

#endif // ROCKETNET_PROXY_WASM_WASMPLATFORM_H
