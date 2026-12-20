// SPDX-License-Identifier: MIT
//
// toe::target — the compiler and the CPU's vector unit, read ONCE for toe.
//
// toe stands alone (no jaal, no mayag), so it has its own one reader; every
// other toe file tests TOE_ISA_* or calls what is defined here, never
// __SSE2__ / __aarch64__ / _M_X64 / __builtin_*. The ISA definitions match
// jaal/meta/target.hpp's JAAL_ISA_* exactly, and hand (which sees both)
// static_asserts that they agree (src/core/term.cpp), so the stack still has
// one answer. Each is always defined, 0 or 1.
//
// (The old inline test was `__x86_64__ || __SSE2__`: MSVC defines neither,
// only _M_X64, so on Windows the parser's hot loop silently ran scalar.)

#ifndef TOE_CORE_TARGET_HPP
#define TOE_CORE_TARGET_HPP

#if defined(__ARM_NEON) || defined(__ARM_NEON__) || defined(__aarch64__)
#define TOE_ISA_NEON 1
#else
#define TOE_ISA_NEON 0
#endif
#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#define TOE_ISA_SSE2 1
#else
#define TOE_ISA_SSE2 0
#endif
#if defined(__AVX2__)
#define TOE_ISA_AVX2 1
#else
#define TOE_ISA_AVX2 0
#endif
// The OS, where toe needs it: Linux offers transparent huge pages for the
// scrollback arena (term/rowring.hpp). Always defined, 0 or 1.
#if defined(__linux__)
#define TOE_OS_LINUX 1
#else
#define TOE_OS_LINUX 0
#endif
// POSIX files and shared memory: kitty graphics' t=f / t=t / t=s media.
#if defined(__unix__) || defined(__APPLE__)
#define TOE_OS_POSIX 1
#else
#define TOE_OS_POSIX 0
#endif

#if !defined(__GNUC__) && !defined(__clang__) && TOE_ISA_SSE2
#include <xmmintrin.h>
#endif
// GCC or clang: they take a per-function ISA (target attribute) and answer
// a run-time CPU question (__builtin_cpu_supports). Always defined, 0 or 1.
#if defined(__GNUC__) || defined(__clang__)
#define TOE_CC_GNU 1
#else
#define TOE_CC_GNU 0
#endif
// Out-of-line (and, where the compiler has it, cold) functions. Spelled per
// compiler: MSVC ignores [[gnu::...]] with a warning (C5030).
#if TOE_CC_GNU
#define TOE_NOINLINE [[gnu::noinline]]
#define TOE_COLD [[gnu::noinline, gnu::cold]]
#elif defined(_MSC_VER)
#define TOE_NOINLINE __declspec(noinline)
#define TOE_COLD __declspec(noinline)
#else
#define TOE_NOINLINE
#define TOE_COLD
#endif
// SSSE3 code compiled per function and called behind cpu_has_ssse3(), so
// the binary still runs on the x86-64 baseline (the UTF-8 run decoder,
// vt/simd_scan.hpp). TOE_TARGET_SSSE3 marks such a function.
#if TOE_ISA_SSE2 && TOE_CC_GNU && !defined(TOE_FORCE_SCALAR)
#define TOE_ISA_SSSE3_DISPATCH 1
#define TOE_TARGET_SSSE3 __attribute__((target("ssse3")))
#else
#define TOE_ISA_SSSE3_DISPATCH 0
#define TOE_TARGET_SSSE3
#endif

namespace toe {
/// A hint that the cache line at `p` is about to be written. The one place
/// toe spells it: GCC and clang have a builtin, MSVC an SSE intrinsic, and
/// anywhere else it is nothing (a hint may always be dropped).
inline void prefetch_for_write([[maybe_unused]] const void *p) noexcept {
#if defined(__GNUC__) || defined(__clang__)
    __builtin_prefetch(p, 1, 3);  // (for write, kept: the next line is written right after)
#elif TOE_ISA_SSE2
    _mm_prefetch(static_cast<const char *>(p), _MM_HINT_NTA);
#endif
}
/// Does this CPU run SSSE3 (TOE_ISA_SSSE3_DISPATCH code)? Asked once.
inline bool cpu_has_ssse3() noexcept {
#if TOE_ISA_SSSE3_DISPATCH
    static const bool yes = [] {
        __builtin_cpu_init();
        return __builtin_cpu_supports("ssse3") != 0;
    }();
    return yes;
#else
    return false;
#endif
}
} // namespace toe

#endif // TOE_CORE_TARGET_HPP
