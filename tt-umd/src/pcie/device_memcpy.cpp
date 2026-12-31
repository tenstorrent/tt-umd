// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "device_memcpy.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>

#include "pcie/device_order_barrier.hpp"
#include "pcie/memcpy_timing_recorder.hpp"
#include "tt-umd-utils/op_timeout_guard.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt-umd/utils/mmio_timeout_config.hpp"

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace tt::umd {

namespace {

// Builds the per-op timeout guard for the MMIO transfer routines: the configured budget, the on_timeout
// callback, and an overrun action that throws DeviceTimeoutError. `bytes_remaining` is captured by
// reference so the error reflects how much was left when the stall fired. on_timeout must not re-enter
// the stalled op (see the on_timeout docs in the header).
auto make_mmio_timeout_guard(
    const char* op_verb,
    std::size_t total_bytes,
    const std::size_t& bytes_remaining,
    const std::function<bool()>& on_timeout) {
    const auto budget = MmioTimeoutConfig::get_op_timeout();
    return OpTimeoutGuard(
        budget,
        on_timeout,
        [op_verb, budget, total_bytes, &bytes_remaining](std::chrono::nanoseconds delta, std::size_t op_bytes) {
            UMD_THROW(error::DeviceTimeoutError, op_verb, op_bytes, delta, budget, bytes_remaining, total_bytes);
        });
}

// Opt-in per-op MMIO timing instrumentation, toggled by TT_UMD_MEMCPY_TIMING.
const bool MEMCPY_TIMING_ENABLED = std::getenv("TT_UMD_MEMCPY_TIMING") != nullptr;

// Multi-store writes check the timeout once per this many bytes. Reading the clock between two stores to the
// same 64-byte line can make the CPU flush its write-combining buffer early (seen on AMD Zen 4), which turns
// each store into its own PCIe write. The upper bound keeps a healthy group far below the timeout budget,
// which a check around a whole large transfer would exceed.
constexpr std::size_t MAX_BYTES_PER_TIMEOUT_CHECK = 256;

// Bulk x86 AVX2 write loops check the per-op timeout once per 4 KB (16 x 256-byte blocks).
// Even on the slowest healthy path (STRICT ordering at ~256 MB/s), 4 KB completes in ~15 us —
// well under the 2 ms default budget — while eliminating 16x steady_clock::now() overhead that
// otherwise halves RELAXED write-combining bandwidth (~3.9 GB/s -> ~7.6 GB/s on Blackhole p150a).
constexpr std::size_t MAX_BULK_BYTES_PER_TIMEOUT_CHECK = 4096;

// Phases 2-5 of memcpy_to_device, for at most MAX_BYTES_PER_TIMEOUT_CHECK bytes. Deliberately has no timeout
// checks between its stores; the caller times it as one unit.
void write_tail(volatile std::uint8_t* d, const std::uint8_t* s, std::size_t size) {
#if defined(__x86_64__) || defined(_M_X64)
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast).
    auto* d_simd = const_cast<std::uint8_t*>(static_cast<const volatile std::uint8_t*>(d));

    // The SIMD stores are not volatile. The signal fences are compiler-only barriers that keep the stores in
    // order and stop the compiler from turning the loop into a memcpy call, which could write bytes twice.

    // Phase 2: Remaining 32-byte chunks.
    while (size >= 32) {
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d_simd), v);
        std::atomic_signal_fence(std::memory_order_seq_cst);
        d_simd += 32;
        s += 32;
        size -= 32;
    }

    // Phase 3: Remaining 16-byte chunk.
    if (size >= 16) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(d_simd), v);
        std::atomic_signal_fence(std::memory_order_seq_cst);
        d_simd += 16;
        s += 16;
        size -= 16;
    }

    d = reinterpret_cast<volatile std::uint8_t*>(d_simd);
#endif

    // Phase 4: Remaining 4-byte chunks.
    while (size >= 4) {
        std::uint32_t tmp;
        std::memcpy(&tmp, s, sizeof(tmp));
        *reinterpret_cast<volatile std::uint32_t*>(d) = tmp;
        d += 4;
        s += 4;
        size -= 4;
    }

    // Phase 5: Trailing bytes (0-3) using byte-wide volatile stores.
    while (size > 0) {
        *d++ = *s++;
        size--;
    }
}

}  // namespace

// The single-word scalar transfers below get the same per-op budget as the bulk memcpy paths:
// the volatile store/load is bracketed by a steady_clock sample and checked via the timeout guard, so
// a slow-but-completing op (e.g. a ~700 ms read of a hung NOC register) trips the timeout instead of
// silently returning. The check brackets each op, so it bounds a slow-but-completing access but cannot
// preempt a CPU already stalled mid-access; SIGBUS covers only mapping invalidation (e.g. on reset),
// not a stall.
void write16_to_device(volatile void* dest, std::uint16_t value, const std::function<bool()>& on_timeout) {
    std::size_t remaining = 0;
    auto timer = make_mmio_timeout_guard("store", sizeof(value), remaining, on_timeout);
    auto t = std::chrono::steady_clock::now();
    *reinterpret_cast<volatile std::uint16_t*>(dest) = value;
    timer.record_and_check(t, sizeof(value));
}

void write32_to_device(volatile void* dest, std::uint32_t value, const std::function<bool()>& on_timeout) {
    std::size_t remaining = 0;
    auto timer = make_mmio_timeout_guard("store", sizeof(value), remaining, on_timeout);
    auto t = std::chrono::steady_clock::now();
    *reinterpret_cast<volatile std::uint32_t*>(dest) = value;
    timer.record_and_check(t, sizeof(value));
}

void write64_to_device(volatile void* dest, std::uint64_t value, const std::function<bool()>& on_timeout) {
    std::size_t remaining = 0;
    auto timer = make_mmio_timeout_guard("store", sizeof(value), remaining, on_timeout);
    auto t = std::chrono::steady_clock::now();
    *reinterpret_cast<volatile std::uint64_t*>(dest) = value;
    timer.record_and_check(t, sizeof(value));
}

std::uint16_t read16_from_device(const volatile void* src, const std::function<bool()>& on_timeout) {
    std::size_t remaining = 0;
    auto timer = make_mmio_timeout_guard("load", sizeof(std::uint16_t), remaining, on_timeout);
    auto t = std::chrono::steady_clock::now();
    std::uint16_t value = *reinterpret_cast<const volatile std::uint16_t*>(src);
    timer.record_and_check(t, sizeof(value));
    return value;
}

std::uint32_t read32_from_device(const volatile void* src, const std::function<bool()>& on_timeout) {
    std::size_t remaining = 0;
    auto timer = make_mmio_timeout_guard("load", sizeof(std::uint32_t), remaining, on_timeout);
    auto t = std::chrono::steady_clock::now();
    std::uint32_t value = *reinterpret_cast<const volatile std::uint32_t*>(src);
    timer.record_and_check(t, sizeof(value));
    return value;
}

std::uint64_t read64_from_device(const volatile void* src, const std::function<bool()>& on_timeout) {
    std::size_t remaining = 0;
    auto timer = make_mmio_timeout_guard("load", sizeof(std::uint64_t), remaining, on_timeout);
    auto t = std::chrono::steady_clock::now();
    std::uint64_t value = *reinterpret_cast<const volatile std::uint64_t*>(src);
    timer.record_and_check(t, sizeof(value));
    return value;
}

void write_words_to_device(
    volatile std::uint32_t* dest,
    const std::uint32_t* src,
    std::size_t word_count,
    const std::function<bool()>& on_timeout) {
    constexpr std::size_t max_words_per_check = MAX_BYTES_PER_TIMEOUT_CHECK / sizeof(std::uint32_t);
    const std::size_t total_bytes = word_count * sizeof(std::uint32_t);
    std::size_t bytes_remaining = total_bytes;
    auto timer = make_mmio_timeout_guard("store", total_bytes, bytes_remaining, on_timeout);

    while (word_count > 0) {
        const std::size_t group_words = std::min(word_count, max_words_per_check);
        const std::size_t group_bytes = group_words * sizeof(std::uint32_t);
        auto t = std::chrono::steady_clock::now();
        for (std::size_t i = 0; i < group_words; ++i) {
            *dest++ = *src++;
        }
        timer.record_and_check(t, group_bytes);
        word_count -= group_words;
        bytes_remaining -= group_bytes;
    }
}

void memcpy_to_device(volatile void* dest, const void* src, std::size_t size, const std::function<bool()>& on_timeout) {
    const std::size_t original_size = size;
    auto* d = static_cast<volatile std::uint8_t*>(dest);
    auto* s = static_cast<const std::uint8_t*>(src);

    const bool check_timeout = (MmioTimeoutConfig::get_op_timeout().count() != 0) || MEMCPY_TIMING_ENABLED;
    auto timer = make_mmio_timeout_guard("store", original_size, size, on_timeout);
    MemcpyTimingRecorder recorder("memcpy_to_device", original_size, MEMCPY_TIMING_ENABLED);
    auto check = [&recorder, &timer](std::chrono::steady_clock::time_point t, std::uint32_t bytes) {
        recorder.record(t, bytes);
        timer.record_and_check(t, bytes);
    };

    // Phase 0: Align device destination to 4 bytes using byte-wide volatile stores.
    while (size > 0 && (reinterpret_cast<std::uintptr_t>(d) % 4) != 0) {
        if (check_timeout) {
            auto t = std::chrono::steady_clock::now();
            *d++ = *s++;
            size--;
            check(t, 1);
        } else {
            *d++ = *s++;
            size--;
        }
    }

#if defined(__x86_64__) || defined(_M_X64)
    // Peel unaligned head up to a 64-byte cache-line boundary before AVX2 bulk stores so
    // write-combining stores never split 64-byte lines across PCIe transactions.
    if (size >= 256) {
        const std::size_t misalign = reinterpret_cast<std::uintptr_t>(d) & 63u;
        if (misalign != 0) {
            const std::size_t peel = 64u - misalign;
            if (check_timeout) {
                auto t = std::chrono::steady_clock::now();
                write_tail(d, s, peel);
                check(t, static_cast<std::uint32_t>(peel));
            } else {
                write_tail(d, s, peel);
            }
            d += peel;
            s += peel;
            size -= peel;
        }
    }

    // The AVX2 intrinsics below are not themselves volatile. Signal fences bound compiler
    // reordering within each 256-byte block and prevent lowering to libc memcpy.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast).
    auto* d_simd = const_cast<std::uint8_t*>(static_cast<const volatile std::uint8_t*>(d));

    // Phase 1: Bulk 256-byte blocks (8 x 32-byte AVX2 stores).
    // After this loop, 0 <= size < 256; remaining bytes are handled by Phases 2-5.
    if (!check_timeout) {
        while (size >= 256) {
            __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s));
            __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 32));
            __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 64));
            __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 96));
            __m256i v4 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 128));
            __m256i v5 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 160));
            __m256i v6 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 192));
            __m256i v7 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + 224));

            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d_simd), v0);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d_simd + 32), v1);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d_simd + 64), v2);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d_simd + 96), v3);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d_simd + 128), v4);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d_simd + 160), v5);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d_simd + 192), v6);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(d_simd + 224), v7);
            std::atomic_signal_fence(std::memory_order_seq_cst);

            d_simd += 256;
            s += 256;
            size -= 256;
        }
    } else {
        while (size >= 256) {
            const std::size_t chunk_bytes = std::min(size & ~std::size_t{255}, MAX_BULK_BYTES_PER_TIMEOUT_CHECK);
            auto t = std::chrono::steady_clock::now();
            for (std::size_t off = 0; off < chunk_bytes; off += 256) {
                __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + off));
                __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + off + 32));
                __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + off + 64));
                __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + off + 96));
                __m256i v4 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + off + 128));
                __m256i v5 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + off + 160));
                __m256i v6 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + off + 192));
                __m256i v7 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + off + 224));

                _mm256_storeu_si256(reinterpret_cast<__m256i*>(d_simd + off), v0);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(d_simd + off + 32), v1);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(d_simd + off + 64), v2);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(d_simd + off + 96), v3);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(d_simd + off + 128), v4);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(d_simd + off + 160), v5);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(d_simd + off + 192), v6);
                _mm256_storeu_si256(reinterpret_cast<__m256i*>(d_simd + off + 224), v7);
                std::atomic_signal_fence(std::memory_order_seq_cst);
            }
            check(t, static_cast<std::uint32_t>(chunk_bytes));

            d_simd += chunk_bytes;
            s += chunk_bytes;
            size -= chunk_bytes;
        }
    }

    d = reinterpret_cast<volatile std::uint8_t*>(d_simd);

#elif defined(__riscv) && (__riscv_xlen == 64)
    // riscv64: the generic GNUC path below copies through vector types declared aligned(1), which
    // forces byte-granular device accesses on both profiles — 16 individual sb where there is no
    // vector unit, vsetivli e8 + vse8.v where there is. Sub-word posted writes are not safe for
    // every device target reachable through the BAR (the ARC CSM mangles them), so use explicit
    // 8-byte volatile stores, the widest scalar access the base ISA guarantees; d is 4-byte
    // aligned after Phase 0.
    while (size >= 8 && (reinterpret_cast<std::uintptr_t>(d) % 8) != 0) {
        std::uint32_t tmp;
        std::memcpy(&tmp, s, sizeof(tmp));
        auto t = std::chrono::steady_clock::now();
        *reinterpret_cast<volatile std::uint32_t*>(d) = tmp;
        check(t, 4);
        d += 4;
        s += 4;
        size -= 4;
    }
    while (size >= 64) {
        auto t = std::chrono::steady_clock::now();
        for (int j = 0; j < 8; ++j) {
            std::uint64_t tmp;
            std::memcpy(&tmp, s, sizeof(tmp));
            *reinterpret_cast<volatile std::uint64_t*>(d) = tmp;
            d += 8;
            s += 8;
        }
        check(t, 64);
        size -= 64;
    }
    while (size >= 8) {
        std::uint64_t tmp;
        std::memcpy(&tmp, s, sizeof(tmp));
        auto t = std::chrono::steady_clock::now();
        *reinterpret_cast<volatile std::uint64_t*>(d) = tmp;
        check(t, 8);
        d += 8;
        s += 8;
        size -= 8;
    }
#elif defined(__GNUC__)
    // Like the x86 path, these wide stores are not volatile — compiler reordering is
    // bounded by the barrier at the end of the function. Clang lowers __builtin_nontemporal_store
    // to STNP, GCC emits regular STP. Through a write-combined mapping (Normal Non-cacheable
    // memory on AArch64) the CPU may reorder either of them with other stores.

    // Further align destination to 16 bytes: STP Q / STNP Q to Device/UC memory (PCIe BAR)
    // require 16-byte-aligned addresses; Phase 0 only guaranteed 4-byte alignment.
    while (size >= 4 && (reinterpret_cast<std::uintptr_t>(d) % 16) != 0) {
        std::uint32_t tmp;
        std::memcpy(&tmp, s, sizeof(tmp));
        *reinterpret_cast<volatile std::uint32_t*>(d) = tmp;
        d += 4;
        s += 4;
        size -= 4;
    }

    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast).
    auto* d_wide = const_cast<std::uint8_t*>(static_cast<const volatile std::uint8_t*>(d));

    // aligned(1) does not suppress STNP: Clang emits ldp q1,q0 / stnp q1,q0 regardless
    // of the alignment attribute (verified via objdump on AArch64 with Clang 22).
    typedef std::uint8_t __attribute__((vector_size(32), aligned(1))) v32;
    typedef std::uint8_t __attribute__((vector_size(16), aligned(1))) v16;
    // 2 KB ahead: hides ~100 ns AArch64 DRAM latency at typical PCIe DMA write rates.
    constexpr std::size_t prefetch_distance = 2048;

    // Phase 1: 256-byte blocks (8 x 32-byte stores).
    // The prefetch is issued once per 32-byte chunk (not hoisted to the outer loop) so
    // that after unrolling the compiler issues 8 prfm instructions covering 8 distinct
    // cache lines (+2048..+2272 bytes ahead). Hoisting to one prefetch per 256-byte block
    // would fetch only a single cache line ahead, leaving the other 7 uncovered.
    while (size >= 256) {
        for (int j = 0; j < 8; ++j) {
            __builtin_prefetch(s + prefetch_distance, 0, 0);
            v32 chunk;
            __builtin_memcpy(&chunk, s, 32);
#if defined(__clang__)
            __builtin_nontemporal_store(chunk, reinterpret_cast<v32*>(d_wide));
#else
            __builtin_memcpy(d_wide, &chunk, 32);
#endif
            s += 32;
            d_wide += 32;
        }
        size -= 256;
    }

    // Phase 2: Remaining 32-byte chunks.
    while (size >= 32) {
        __builtin_prefetch(s + prefetch_distance, 0, 0);
        v32 chunk;
        __builtin_memcpy(&chunk, s, 32);
#if defined(__clang__)
        __builtin_nontemporal_store(chunk, reinterpret_cast<v32*>(d_wide));
#else
        __builtin_memcpy(d_wide, &chunk, 32);
#endif
        s += 32;
        d_wide += 32;
        size -= 32;
    }

    // Phase 3: Remaining 16-byte chunk.
    if (size >= 16) {
        v16 chunk;
        __builtin_memcpy(&chunk, s, 16);
#if defined(__clang__)
        __builtin_nontemporal_store(chunk, reinterpret_cast<v16*>(d_wide));
#else
        __builtin_memcpy(d_wide, &chunk, 16);
#endif
        s += 16;
        d_wide += 16;
        size -= 16;
    }

    d = reinterpret_cast<volatile std::uint8_t*>(d_wide);
#endif

    // Phases 2-5: everything left after the bulk blocks. That is a single group, except on architectures
    // without a bulk path above, where it is the whole transfer.
    while (size > 0) {
        const std::size_t group_bytes = std::min(size, MAX_BYTES_PER_TIMEOUT_CHECK);
        if (check_timeout) {
            auto t = std::chrono::steady_clock::now();
            write_tail(d, s, group_bytes);
            check(t, static_cast<std::uint32_t>(group_bytes));
        } else {
            write_tail(d, s, group_bytes);
        }
        d += group_bytes;
        s += group_bytes;
        size -= group_bytes;
    }

    // Order the whole copy before anything the caller writes next, such as a doorbell through an
    // uncached mapping. A C++ release fence is not enough: it is DMB ISH on AArch64, and the
    // device is outside the inner shareable domain.
    device_order_barrier();
}

void memcpy_from_device(
    void* dest, const volatile void* src, std::size_t size, const std::function<bool()>& on_timeout) {
    const std::size_t original_size = size;
    auto* d = static_cast<std::uint8_t*>(dest);
    auto* s = static_cast<const volatile std::uint8_t*>(src);

    auto timer = make_mmio_timeout_guard("load", original_size, size, on_timeout);
    MemcpyTimingRecorder recorder("memcpy_from_device", original_size, MEMCPY_TIMING_ENABLED);
    auto check = [&recorder, &timer](std::chrono::steady_clock::time_point t, std::uint32_t bytes) {
        recorder.record(t, bytes);
        timer.record_and_check(t, bytes);
    };

    // Phase 0: Align device source to 4 bytes using byte-wide volatile loads.
    while (size > 0 && (reinterpret_cast<std::uintptr_t>(s) % 4) != 0) {
        auto t = std::chrono::steady_clock::now();
        *d++ = *s++;
        size--;
        check(t, 1);
    }

#if defined(__x86_64__) || defined(_M_X64)
    // See memcpy_to_device for the volatile-ordering / compiler-barrier reasoning.
    // The bulk loop checks the timeout once per 256-byte block (after all 8 unrolled
    // AVX2 loads), so the CPU can keep 8 non-posted PCIe reads in flight concurrently
    // within a block. Coarser checks in the tail phases (1 per 32/16/4/byte op) keep
    // detection responsive even at sub-256-byte granularity.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast).
    auto* s_simd = const_cast<std::uint8_t*>(static_cast<const volatile std::uint8_t*>(s));

    // Phase 1: Bulk 256-byte blocks (8 x 32-byte AVX2 unaligned loads).
    // After this loop, 0 <= size < 256; remaining bytes are handled by Phases 2-5.
    while (size >= 256) {
        // All 8 loads come from TLB-mapped device memory. One timeout check after the
        // whole 256-byte block restores the 8-way non-posted-read pipeline (the CPU can
        // have up to 8 reads outstanding concurrently) while still detecting any stall.
        auto t = std::chrono::steady_clock::now();
        __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s_simd));
        __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s_simd + 32));
        __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s_simd + 64));
        __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s_simd + 96));
        __m256i v4 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s_simd + 128));
        __m256i v5 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s_simd + 160));
        __m256i v6 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s_simd + 192));
        __m256i v7 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s_simd + 224));
        check(t, 256);

        // Stores go to host memory (d) — no TLB access, not instrumented.
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d), v0);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 32), v1);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 64), v2);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 96), v3);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 128), v4);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 160), v5);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 192), v6);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + 224), v7);

        d += 256;
        s_simd += 256;
        size -= 256;
    }

    // Phase 2: Remaining 32-byte chunks.
    while (size >= 32) {
        auto t = std::chrono::steady_clock::now();
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s_simd));
        check(t, 32);
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d), v);
        d += 32;
        s_simd += 32;
        size -= 32;
    }

    // Phase 3: Remaining 16-byte chunk.
    if (size >= 16) {
        auto t = std::chrono::steady_clock::now();
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(s_simd));
        check(t, 16);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(d), v);
        d += 16;
        s_simd += 16;
        size -= 16;
    }

    s = reinterpret_cast<const volatile std::uint8_t*>(s_simd);

#elif defined(__riscv) && (__riscv_xlen == 64)
    // riscv64: mirror of the store path above — explicit 8-byte volatile loads rather than the
    // aligned(1) vector copies, which lower to byte loads here.
    while (size >= 8 && (reinterpret_cast<std::uintptr_t>(s) % 8) != 0) {
        auto t = std::chrono::steady_clock::now();
        std::uint32_t tmp = *reinterpret_cast<const volatile std::uint32_t*>(s);
        check(t, 4);
        std::memcpy(d, &tmp, sizeof(tmp));
        d += 4;
        s += 4;
        size -= 4;
    }
    while (size >= 64) {
        auto t = std::chrono::steady_clock::now();
        for (int j = 0; j < 8; ++j) {
            std::uint64_t tmp = *reinterpret_cast<const volatile std::uint64_t*>(s);
            std::memcpy(d, &tmp, sizeof(tmp));
            d += 8;
            s += 8;
        }
        check(t, 64);
        size -= 64;
    }
    while (size >= 8) {
        auto t = std::chrono::steady_clock::now();
        std::uint64_t tmp = *reinterpret_cast<const volatile std::uint64_t*>(s);
        check(t, 8);
        std::memcpy(d, &tmp, sizeof(tmp));
        d += 8;
        s += 8;
        size -= 8;
    }
#elif defined(__GNUC__)
    // GCC/Clang non-x86: vector extensions + __builtin_memcpy (LDP/STP on AArch64).

    // Further align source to 16 bytes: LDR Q / LDP Q from Device/UC memory (PCIe BAR)
    // require 16-byte-aligned addresses; Phase 0 only guaranteed 4-byte alignment.
    while (size >= 4 && (reinterpret_cast<std::uintptr_t>(s) % 16) != 0) {
        std::uint32_t tmp = *reinterpret_cast<const volatile std::uint32_t*>(s);
        std::memcpy(d, &tmp, sizeof(tmp));
        d += 4;
        s += 4;
        size -= 4;
    }

    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast).
    auto* s_wide = const_cast<std::uint8_t*>(static_cast<const volatile std::uint8_t*>(s));

    typedef std::uint8_t __attribute__((vector_size(32), aligned(1))) v32;
    typedef std::uint8_t __attribute__((vector_size(16), aligned(1))) v16;
    // 2 KB ahead: hides ~100 ns AArch64 DRAM latency at typical PCIe DMA read rates.
    constexpr std::size_t prefetch_distance = 2048;

    // Phase 1: 256-byte blocks (8 x 32-byte loads).
    while (size >= 256) {
        for (int j = 0; j < 8; ++j) {
            __builtin_prefetch(s_wide + prefetch_distance, 0, 0);
            v32 chunk;
            __builtin_memcpy(&chunk, s_wide, 32);
            __builtin_memcpy(d, &chunk, 32);
            s_wide += 32;
            d += 32;
        }
        size -= 256;
    }

    // Phase 2: Remaining 32-byte chunks.
    while (size >= 32) {
        __builtin_prefetch(s_wide + prefetch_distance, 0, 0);
        v32 chunk;
        __builtin_memcpy(&chunk, s_wide, 32);
        __builtin_memcpy(d, &chunk, 32);
        s_wide += 32;
        d += 32;
        size -= 32;
    }

    // Phase 3: Remaining 16-byte chunk.
    if (size >= 16) {
        v16 chunk;
        __builtin_memcpy(&chunk, s_wide, 16);
        __builtin_memcpy(d, &chunk, 16);
        s_wide += 16;
        d += 16;
        size -= 16;
    }

    s = reinterpret_cast<const volatile std::uint8_t*>(s_wide);
#endif

    // Phase 4: Remaining 4-byte chunks.
    while (size >= 4) {
        auto t = std::chrono::steady_clock::now();
        std::uint32_t tmp = *reinterpret_cast<const volatile std::uint32_t*>(s);
        check(t, 4);
        std::memcpy(d, &tmp, sizeof(tmp));
        d += 4;
        s += 4;
        size -= 4;
    }

    // Phase 5: Trailing bytes (0-3) using byte-wide volatile loads.
    while (size > 0) {
        auto t = std::chrono::steady_clock::now();
        *d++ = *s++;
        size--;
        check(t, 1);
    }
}

}  // namespace tt::umd
