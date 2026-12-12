// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>

/**
 * Register offsets inside one CCE's control view: the DRAM_CCE_CTRL or ETH_CCE_CTRL role of a
 * chiplet address table, which selects the CCE by its core. Every register is 64 bits wide.
 */
namespace tt::umd::cce {

inline constexpr uint32_t NUM_HARTS = 8;

/** Reset vector of hart @p hart, 0..NUM_HARTS - 1. */
constexpr uint64_t reset_vector_offset(uint32_t hart) { return 8 * static_cast<uint64_t>(hart); }

/** Bit 0 is the uncore, bit 1 + n hart n; 1 = released. */
inline constexpr uint64_t PF_CTRL_RESET_OFFSET = 0x20'0000;
inline constexpr uint64_t PF_CTRL_RESET_UNCORE_BIT = uint64_t{1} << 0;

/** Bit of hart @p hart in PF_CTRL_RESET. */
constexpr uint64_t pf_ctrl_reset_hart_bit(uint32_t hart) { return uint64_t{1} << (1 + hart); }

/** DMRISC address remap, Mimir CCEs only. Addresses are bytes, 64-byte aligned. */
inline constexpr uint64_t DMRISC_REMAP_OFFSET = 0x20'2000;
inline constexpr uint64_t DMRISC_REMAP_ENTRY_STRIDE = 0x20;
inline constexpr uint64_t DMRISC_REMAP_START = 0x00;
inline constexpr uint64_t DMRISC_REMAP_END = 0x08;
inline constexpr uint64_t DMRISC_REMAP_LOCAL_BASE = 0x10;
inline constexpr uint64_t DMRISC_REMAP_VALID = 0x18;

/** Offset of field @p field (one of the DMRISC_REMAP_* field offsets) of remap entry @p entry. */
constexpr uint64_t dmrisc_remap_offset(uint32_t entry, uint64_t field) {
    return DMRISC_REMAP_OFFSET + DMRISC_REMAP_ENTRY_STRIDE * entry + field;
}

}  // namespace tt::umd::cce
