// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>

#include "tt-umd/coordinates/att/att_map.hpp"

namespace tt::umd::att {

/**
 * Address tables of the Grendel chiplet packages that have no Quasar: one or two Mimirs, and two
 * Mimirs with a Keraunos (mmk). These models program no NOC address translation table, so the
 * tables are host-side fixed offsets in MapData form, for EndpointResolver; nothing reads them back
 * from hardware. GRENDEL_QSR1_MAP is the qsr.s1 map and is not used for these packages.
 *
 * Handles (soc descriptor coordinates, package_offset 0): Mimir i CCE c, a DRAM core, is (2i + c, 0);
 * Mimir i's SMC is (i, 1); Keraunos HSIO tile h CCE c, an eth core, is (4 + c, h). The Mimir rows
 * hold for every package; the eth rows are reached only by descriptors that list eth cores.
 *
 * A Keraunos CCE1's SRAM is also reached at its native base, 4 MiB, where its firmware is linked.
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

// SPA selector i: DRAM core (2i, 0); selector 16 + i: DRAM core (2i + 1, 0).
inline constexpr uint16_t GRENDEL_CHIPLET_SPA_DRAM_ENDPOINT_WORDS[] = {
    0x000,  0x002,  0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff,
    0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff,
    0x001,  0x003,
};

// SPA selector 16 (h + 1) + 10 + c: eth core (4 + c, h).
inline constexpr uint16_t GRENDEL_CHIPLET_SPA_ETH_CCE_L1_ENDPOINT_WORDS[] = {
    0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff,
    0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff,
    0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff,
    0xffff, 0xffff, 0x004,  0x005,  0xffff, 0xffff, 0xffff, 0xffff,
    0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff,
    0xffff, 0xffff, 0x044,  0x045,  0xffff, 0xffff, 0xffff, 0xffff,
    0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff,
    0xffff, 0xffff, 0x084,  0x085,  0xffff, 0xffff, 0xffff, 0xffff,
    0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff,
    0xffff, 0xffff, 0x0c4,  0x0c5,
};

// Native base of each row above: 4 MiB for CCE1 (selector 16 (h + 1) + 11).
inline constexpr uint64_t GRENDEL_CHIPLET_SPA_ETH_CCE_L1_NATIVE_BASE[] = {
    0,         0,         0,         0,         0,         0,         0,         0,
    0,         0,         0,         0,         0,         0,         0,         0,
    0,         0,         0,         0,         0,         0,         0,         0,
    0,         0,         0,         0x40'0000, 0,         0,         0,         0,
    0,         0,         0,         0,         0,         0,         0,         0,
    0,         0,         0,         0x40'0000, 0,         0,         0,         0,
    0,         0,         0,         0,         0,         0,         0,         0,
    0,         0,         0,         0x40'0000, 0,         0,         0,         0,
    0,         0,         0,         0,         0,         0,         0,         0,
    0,         0,         0,         0x40'0000,
};

// SPA selector 4 (h + 1) + c: eth core (4 + c, h).
inline constexpr uint16_t GRENDEL_CHIPLET_SPA_ETH_CCE_CTRL_ENDPOINT_WORDS[] = {
    0xffff, 0xffff, 0xffff, 0xffff, 0x004,  0x005,  0xffff, 0xffff,
    0x044,  0x045,  0xffff, 0xffff, 0x084,  0x085,  0xffff, 0xffff,
    0x0c4,  0x0c5,
};

// clang-format on

/**
 * Chiplet-local table. The flat address is a host-side encoding of a chiplet and its local AXI
 * address (Mimir: config at 0x0, CCE SRAM at 0x4000'0000, GDDR at 0x8'0000'0000; Keraunos: HSIO tile
 * h at 0x2000'0000 + h * 64 MiB, CCE SRAM 40 MiB above the tile), never a NOC address.
 */
inline constexpr MapData GRENDEL_CHIPLET_LOCAL_MAP{
    .windows = {{
        // WORKER: absent.
        Window{},
        // DRAM: GDDR, one 8 GiB slot per DRAM core; both cores of a Mimir reach the same GDDR.
        Window{
            .compare = 0x8'0000'0000,
            .mask_bits = 35,
            .endpoint_shift = 33,
            .endpoint_size = 2,
            .endpoint_table_offset = 0,
            .translate_address = false,
        },
        // FULL_TILE: Mimir config aperture, 128 MiB per Mimir, reached from its SMC.
        Window{
            .compare = 0x0,
            .mask_bits = 28,
            .endpoint_shift = 27,
            .endpoint_size = 1,
            .endpoint_table_offset = 0,
            .translate_address = false,
        },
        // DRAM_CCE_L1: Mimir CCE SRAM, 4 MiB per CCE.
        Window{
            .compare = 0x4000'0000,
            .mask_bits = 24,
            .endpoint_shift = 22,
            .endpoint_size = 2,
            .endpoint_table_offset = 0,
            .translate_address = false,
        },
        // DRAM_CCE_CTRL: Mimir CCE control view, 16 MiB per CCE inside its Mimir's config aperture.
        Window{
            .compare = 0x0,
            .mask_bits = 28,
            .endpoint_shift = 24,
            .endpoint_size = 4,
            .endpoint_table_offset = 0,
            .translate_address = false,
        },
        // ETH_CCE_L1: Keraunos CCE SRAM, 4 MiB slots.
        Window{
            .compare = 0x2000'0000,
            .mask_bits = 29,
            .endpoint_shift = 22,
            .endpoint_size = 7,
            .endpoint_table_offset = 0,
            .translate_address = false,
        },
        // ETH_CCE_CTRL: Keraunos CCE control view, 16 MiB slots.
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

/**
 * Package-address (SPA) table: the addresses CCE kernels use. No host access resolves through it.
 * Its windows are those of entries 1, 2, 3 and 5 of the qsr.s1 Grendel mask table
 * (models/qsr.s1/att/grendel_address_map_template.yaml in the grendelemulation repo); these models
 * do not program them. Provisional: the placement of the CCE control views and the Keraunos CCE
 * SRAM inside those apertures is inferred, not read.
 */
inline constexpr MapData GRENDEL_CHIPLET_SPA_MAP{
    .windows = {{
        // WORKER: absent.
        Window{},
        // DRAM, mask entry 5: GDDR, 8 GiB slots. Selector i is Mimir i's D2D0 view, 16 + i its D2D1 view.
        Window{
            .compare = 0x1'0000'0000'0000,
            .mask_bits = 38,
            .endpoint_shift = 33,
            .endpoint_size = 5,
            .endpoint_table_offset = 0,
            .translate_address = false,
        },
        // FULL_TILE, mask entry 3: Mimir config, 128 MiB per Mimir.
        Window{
            .compare = 0x13'0000'0000,
            .mask_bits = 31,
            .endpoint_shift = 27,
            .endpoint_size = 4,
            .endpoint_table_offset = 0,
            .translate_address = false,
        },
        // DRAM_CCE_L1, mask entry 2: Mimir CCE SRAM, 4 MiB per CCE.
        Window{
            .compare = 0x12'8000'0000,
            .mask_bits = 27,
            .endpoint_shift = 22,
            .endpoint_size = 5,
            .endpoint_table_offset = 0,
            .translate_address = false,
        },
        // DRAM_CCE_CTRL: Mimir CCE control view, 16 MiB per CCE, inside mask entry 3.
        Window{
            .compare = 0x13'0000'0000,
            .mask_bits = 31,
            .endpoint_shift = 24,
            .endpoint_size = 7,
            .endpoint_table_offset = 0,
            .translate_address = false,
        },
        // ETH_CCE_L1: Keraunos CCE SRAM, 4 MiB slots, inside mask entry 1.
        Window{
            .compare = 0x12'0000'0000,
            .mask_bits = 30,
            .endpoint_shift = 22,
            .endpoint_size = 8,
            .endpoint_table_offset = 0,
            .translate_address = false,
        },
        // ETH_CCE_CTRL: Keraunos CCE control view, 16 MiB slots, inside mask entry 1.
        Window{
            .compare = 0x12'0000'0000,
            .mask_bits = 30,
            .endpoint_shift = 24,
            .endpoint_size = 6,
            .endpoint_table_offset = 0,
            .translate_address = false,
        },
    }},
    .endpoint_words = {{
        {},
        GRENDEL_CHIPLET_SPA_DRAM_ENDPOINT_WORDS,
        GRENDEL_CHIPLET_SMC_ENDPOINT_WORDS,
        GRENDEL_CHIPLET_DRAM_CORE_ENDPOINT_WORDS,
        GRENDEL_CHIPLET_DRAM_CCE_CTRL_ENDPOINT_WORDS,
        GRENDEL_CHIPLET_SPA_ETH_CCE_L1_ENDPOINT_WORDS,
        GRENDEL_CHIPLET_SPA_ETH_CCE_CTRL_ENDPOINT_WORDS,
    }},
    .package_offset_x = 0,
    .package_offset_y = 0,
    .native_base = {{{}, {}, {}, {}, {}, GRENDEL_CHIPLET_SPA_ETH_CCE_L1_NATIVE_BASE, {}}},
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
