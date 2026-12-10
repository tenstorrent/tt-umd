// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// Placeholder declaration; the implementation follows.

#pragma once

#include <cstdint>

namespace tt::umd {

struct GrendelAddressWindows {
    uint64_t dram_base = 0x1000000000000ULL;
    uint64_t dram_stride = 0x200000000ULL;

    uint64_t dram_l1_noc_offset = 0x1280000000ULL;
    uint64_t dram_l1_base = 0x1280000000ULL;
    uint64_t dram_l1_stride = 0x400000ULL;
};

}  // namespace tt::umd
