// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>

#include "tt-umd/coordinates/att/att_map.hpp"

namespace tt::umd::att {

/**
 * Address table of the Grendel chiplet packages that have no Quasar: one or two DRAM chiplets, and two
 * DRAM chiplets with an ethernet chiplet (mmk). These models program no NOC address translation table, so the
 * table is host-side fixed offsets in MapData form, for EndpointResolver; nothing reads it back
 * from hardware. GRENDEL_QSR1_MAP is the qsr.s1 map and is not used for these packages.
 *
 * Handles (soc descriptor coordinates, package_offset 0): DRAM chiplet i CCE c, a DRAM core, is (2i + c, 0);
 * DRAM chiplet i's SMC is (i, 1); ethernet chiplet HSIO tile h CCE c, an eth core, is (4 + c, h). The DRAM chiplet rows
 * hold for every package; the eth rows are reached only by descriptors that list eth cores.
 *
 * An ethernet chiplet CCE1's SRAM is also reached at its native base, 4 MiB, where its firmware is linked.
 */

// clang-format off

// Selector i: SMC (i, 1).
inline constexpr uint16_t GRENDEL_CHIPLET_SMC_ENDPOINT_WORDS[] = {0x040, 0x041};

// Selector 2i + c: DRAM core (2i + c, 0).
inline constexpr uint16_t GRENDEL_CHIPLET_DRAM_CORE_ENDPOINT_WORDS[] = {0x000, 0x001, 0x002, 0x003};

// Selector 8i + 2 + c: DRAM core (2i + c, 0).
inline constexpr uint16_t GRENDEL_CHIPLET_DRAM_CCE_CTRL_ENDPOINT_WORDS[] = {
    0xffff, 0xffff, 0x000,  0x001,  0xffff, 0xffff, 0xffff, 0xffff,
    0xffff, 0xffff, 0x002,  0x003,
};

// Chiplet-local selector 16h + 10 + c: eth core (4 + c, h).
inline constexpr uint16_t GRENDEL_CHIPLET_LOCAL_ETH_CCE_L1_ENDPOINT_WORDS[] = {
    0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff,
    0xffff, 0xffff, 0x004,  0x005,  0xffff, 0xffff, 0xffff, 0xffff,
    0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff,
    0xffff, 0xffff, 0x044,  0x045,  0xffff, 0xffff, 0xffff, 0xffff,
    0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff,
    0xffff, 0xffff, 0x084,  0x085,  0xffff, 0xffff, 0xffff, 0xffff,
    0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff,
    0xffff, 0xffff, 0x0c4,  0x0c5,
};

// Native base of each row above: 4 MiB for CCE1 (selector 16h + 11).
inline constexpr uint64_t GRENDEL_CHIPLET_LOCAL_ETH_CCE_L1_NATIVE_BASE[] = {
    0,         0,         0,         0,         0,         0,         0,         0,
    0,         0,         0,         0x40'0000, 0,         0,         0,         0,
    0,         0,         0,         0,         0,         0,         0,         0,
    0,         0,         0,         0x40'0000, 0,         0,         0,         0,
    0,         0,         0,         0,         0,         0,         0,         0,
    0,         0,         0,         0x40'0000, 0,         0,         0,         0,
    0,         0,         0,         0,         0,         0,         0,         0,
    0,         0,         0,         0x40'0000,
};

// Chiplet-local selector 4h + c: eth core (4 + c, h).
inline constexpr uint16_t GRENDEL_CHIPLET_LOCAL_ETH_CCE_CTRL_ENDPOINT_WORDS[] = {
    0x004,  0x005,  0xffff, 0xffff, 0x044,  0x045,  0xffff, 0xffff,
    0x084,  0x085,  0xffff, 0xffff, 0x0c4,  0x0c5,
};

// clang-format on

/**
 * Chiplet-local table. The flat address is a host-side encoding of a chiplet and its local AXI
 * address (DRAM chiplet: config at 0x0, CCE SRAM at 0x4000'0000, GDDR at 0x8'0000'0000; ethernet chiplet: HSIO tile
 * h at 0x2000'0000 + h * 64 MiB, CCE SRAM 40 MiB above the tile), never a NOC address.
 */
inline constexpr MapData GRENDEL_CHIPLET_LOCAL_MAP{
    .windows = {{
        // WORKER: absent.
        Window{},
        // DRAM: GDDR, one 8 GiB slot per DRAM core; both cores of a DRAM chiplet reach the same GDDR.
        Window{
            .compare = 0x8'0000'0000,
            .mask_bits = 35,
            .endpoint_shift = 33,
            .endpoint_size = 2,
            .endpoint_table_offset = 0,
            .translate_address = false,
        },
        // FULL_TILE: DRAM chiplet config aperture, 128 MiB per DRAM chiplet, reached from its SMC.
        Window{
            .compare = 0x0,
            .mask_bits = 28,
            .endpoint_shift = 27,
            .endpoint_size = 1,
            .endpoint_table_offset = 0,
            .translate_address = false,
        },
        // DRAM_CCE_L1: DRAM chiplet CCE SRAM, 4 MiB per CCE.
        Window{
            .compare = 0x4000'0000,
            .mask_bits = 24,
            .endpoint_shift = 22,
            .endpoint_size = 2,
            .endpoint_table_offset = 0,
            .translate_address = false,
        },
        // DRAM_CCE_CTRL: DRAM chiplet CCE control view, 16 MiB per CCE inside its DRAM chiplet's config aperture.
        Window{
            .compare = 0x0,
            .mask_bits = 28,
            .endpoint_shift = 24,
            .endpoint_size = 4,
            .endpoint_table_offset = 0,
            .translate_address = false,
        },
        // ETH_CCE_L1: ethernet chiplet CCE SRAM, 4 MiB slots.
        Window{
            .compare = 0x2000'0000,
            .mask_bits = 29,
            .endpoint_shift = 22,
            .endpoint_size = 7,
            .endpoint_table_offset = 0,
            .translate_address = false,
        },
        // ETH_CCE_CTRL: ethernet chiplet CCE control view, 16 MiB slots.
        Window{
            .compare = 0x2000'0000,
            .mask_bits = 29,
            .endpoint_shift = 24,
            .endpoint_size = 5,
            .endpoint_table_offset = 0,
            .translate_address = false,
        },
    }},
    .endpoint_words = {{
        {},
        GRENDEL_CHIPLET_DRAM_CORE_ENDPOINT_WORDS,
        GRENDEL_CHIPLET_SMC_ENDPOINT_WORDS,
        GRENDEL_CHIPLET_DRAM_CORE_ENDPOINT_WORDS,
        GRENDEL_CHIPLET_DRAM_CCE_CTRL_ENDPOINT_WORDS,
        GRENDEL_CHIPLET_LOCAL_ETH_CCE_L1_ENDPOINT_WORDS,
        GRENDEL_CHIPLET_LOCAL_ETH_CCE_CTRL_ENDPOINT_WORDS,
    }},
    .package_offset_x = 0,
    .package_offset_y = 0,
    .native_base = {{{}, {}, {}, {}, {}, GRENDEL_CHIPLET_LOCAL_ETH_CCE_L1_NATIVE_BASE, {}}},
    // On a DRAM core, [0x20'0000'0000, +4 GiB) selects the CCE's SRAM and [0x21'0000'0000, +16 MiB) its
    // control view; on an eth core, [0x21'0000'0000, +16 MiB) selects the CCE's control view.
    .local_range = {{
        {},
        {},
        {},
        {.base = 0x20'0000'0000, .size = 0x1'0000'0000},
        {.base = 0x21'0000'0000, .size = 0x100'0000},
        {},
        {.base = 0x21'0000'0000, .size = 0x100'0000},
    }},
};

}  // namespace tt::umd::att
