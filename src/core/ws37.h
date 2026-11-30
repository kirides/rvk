#pragma once

// WS37 (frame-ownership.md 16.28): switches + a prefetch helper of the engine-thread CPU trims.
// RVK_WS37_OFF=<bit mask>: 1 = the BLAS eviction walk runs every frame again, 2 = no prefetch in the RT scene's per-instance loop,
// 4 = no prefetch in the owned pass's op loop. Read once.

#include <intrin.h>

#include <cstdint>
#include <cstdlib>

extern "C" __declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableA(const char* name, char* buffer, unsigned long size);

namespace rvk {

inline std::uint32_t ws37Off() {
    static const std::uint32_t mask = [] {
        // (the Win32 environment: [debug] environment / run.ps1 -Environment entries are set with SetEnvironmentVariableW in DllMain, which the CRT's getenv copy does not see)
        char v[16];
        return GetEnvironmentVariableA("RVK_WS37_OFF", v, sizeof(v)) != 0 ? static_cast<std::uint32_t>(std::strtoul(v, nullptr, 10)) : 0u;
    }();
    return mask;
}

// a hint only: any address (a null / dangling one is harmless, nothing is dereferenced or faulted)
inline void prefetchLine(const void* p) { _mm_prefetch(static_cast<const char*>(p), _MM_HINT_T0); }

}  // namespace rvk
