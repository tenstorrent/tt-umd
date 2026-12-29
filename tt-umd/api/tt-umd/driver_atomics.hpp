// SPDX-FileCopyrightText: © 2023 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

namespace tt_driver_atomics {

#if defined(__x86_64__) || defined(__i386__)
// Store-Any barrier.
static inline __attribute__((always_inline)) void sfence() { _mm_sfence(); }

// Load-Any barrier.
static inline __attribute__((always_inline)) void lfence() { _mm_lfence(); }

// Any-Any barrier.
static inline __attribute__((always_inline)) void mfence() { _mm_mfence(); }

#elif defined(__ARM_ARCH)

static inline __attribute__((always_inline)) void sfence() {
    // Full memory barrier (full system). ARM does not have a Store-Any barrier.
    // https://developer.arm.com/documentation/100941/0101/Barriers
    asm volatile("DMB SY" : : : "memory");
}

static inline __attribute__((always_inline)) void lfence() {
    // Load-Any barrier (full system)
    // https://developer.arm.com/documentation/100941/0101/Barriers
    asm volatile("DMB LD" : : : "memory");
}

static inline __attribute__((always_inline)) void mfence() {
    // Full memory barrier (full system).
    // https://developer.arm.com/documentation/100941/0101/Barriers
    asm volatile("DMB SY" : : : "memory");
}

#elif defined(__riscv)

static inline __attribute__((always_inline)) void sfence() { asm volatile("fence ow, ow" : : : "memory"); }

static inline __attribute__((always_inline)) void lfence() { asm volatile("fence ir, ir" : : : "memory"); }

static inline __attribute__((always_inline)) void mfence() { asm volatile("fence iorw, iorw" : : : "memory"); }

#else
#error "Unsupported architecture"
#endif

// On aarch64 and riscv64, orders every host access before it against every one after it, as the device sees them,
// whatever the memory type of each: uncached and write-combined MMIO as well as host memory shared with the device.
// These hosts give no such order across memory types on their own. On x86 it constrains only the compiler and issues no
// fence instruction, so it adds nothing to the order the CPU itself gives.
static inline __attribute__((always_inline)) void device_order_barrier() {
#if defined(__x86_64__) || defined(__i386__)
    asm volatile("" : : : "memory");
#else
    mfence();
#endif
}

}  // namespace tt_driver_atomics
