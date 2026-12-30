// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "tt-umd/driver_atomics.hpp"

namespace tt::umd {

// On aarch64 and riscv64, orders every host access before it against every one after it, as the device sees them,
// whatever the memory type of each: uncached and write-combined MMIO as well as host memory shared with the device.
// These hosts give no such order across memory types on their own. On x86 it constrains only the compiler and issues no
// fence instruction, so it adds nothing to the order the CPU itself gives.
inline __attribute__((always_inline)) void device_order_barrier() {
#if defined(__x86_64__) || defined(__i386__)
    asm volatile("" : : : "memory");
#else
    tt_driver_atomics::mfence();
#endif
}

}  // namespace tt::umd
