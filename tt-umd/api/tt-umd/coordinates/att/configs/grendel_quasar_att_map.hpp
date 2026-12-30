// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>

#include "tt-umd/coordinates/att/att_map.hpp"

namespace tt::umd::att {

/**
 * The ATT map of the standalone Quasar model (models/quasar in the grendelemulation repo), transcribed
 * from the tables its boot firmware programs: firmware/quasar/smc/quasar_boot/src/att_firmware_data.c,
 * generated from models/quasar/att/topology.yaml.
 *
 * Only the worker L1 window matches qsr.s1's, so this model needs a map of its own rather than
 * grendel_qsr1 with another package offset.
 */

// Mask-table entry 4: TensixNEO L1, one 16 MiB slot per NEO tile.
inline constexpr Window GRENDEL_QUASAR_WORKER_WINDOW{
    .compare = 0x10000000000ULL,
    .mask_bits = 30,
    .endpoint_shift = 24,
    .endpoint_size = 6,
    .endpoint_table_offset = 128,
    .translate_address = true,
};

// Mask-table entry 5: the Mimir GDDR window. The model has no Mimir, so none of its endpoint rows is
// programmed and no core resolves through it.
inline constexpr Window GRENDEL_QUASAR_DRAM_WINDOW{
    .compare = 0x1000000000000ULL,
    .mask_bits = 38,
    .endpoint_shift = 33,
    .endpoint_size = 5,
    .endpoint_table_offset = 96,
    .translate_address = true,
};

// Mask-table entry 10: the per-tile config aperture, one 256 MiB slot per Quasar mesh tile.
inline constexpr Window GRENDEL_QUASAR_FULL_TILE_WINDOW{
    .compare = 0x1800000000ULL,
    .mask_bits = 34,
    .endpoint_shift = 28,
    .endpoint_size = 6,
    .endpoint_table_offset = 256,
    .translate_address = true,
};

// clang-format off

// Endpoint rows 128..159, the NEO grid in row-major order.
inline constexpr uint16_t GRENDEL_QUASAR_WORKER_ENDPOINT_WORDS[] = {
    0x082, 0x083, 0x084, 0x085, 0x086, 0x087, 0x088, 0x089,
    0x0c2, 0x0c3, 0x0c4, 0x0c5, 0x0c6, 0x0c7, 0x0c8, 0x0c9,
    0x102, 0x103, 0x104, 0x105, 0x106, 0x107, 0x108, 0x109,
    0x142, 0x143, 0x144, 0x145, 0x146, 0x147, 0x148, 0x149,
};

// Endpoint rows 256..315, the whole mesh in row-major order from the SMU at (1, 1).
inline constexpr uint16_t GRENDEL_QUASAR_FULL_TILE_ENDPOINT_WORDS[] = {
    0x041, 0x042, 0x043, 0x044, 0x045, 0x046, 0x047, 0x048, 0x049, 0x04a,
    0x081, 0x082, 0x083, 0x084, 0x085, 0x086, 0x087, 0x088, 0x089, 0x08a,
    0x0c1, 0x0c2, 0x0c3, 0x0c4, 0x0c5, 0x0c6, 0x0c7, 0x0c8, 0x0c9, 0x0ca,
    0x101, 0x102, 0x103, 0x104, 0x105, 0x106, 0x107, 0x108, 0x109, 0x10a,
    0x141, 0x142, 0x143, 0x144, 0x145, 0x146, 0x147, 0x148, 0x149, 0x14a,
    0x181, 0x182, 0x183, 0x184, 0x185, 0x186, 0x187, 0x188, 0x189, 0x18a,
};

// clang-format on

inline constexpr MapData GRENDEL_QUASAR_MAP{
    .windows = {{GRENDEL_QUASAR_WORKER_WINDOW, GRENDEL_QUASAR_DRAM_WINDOW, GRENDEL_QUASAR_FULL_TILE_WINDOW}},
    .endpoint_words = {{GRENDEL_QUASAR_WORKER_ENDPOINT_WORDS, {}, GRENDEL_QUASAR_FULL_TILE_ENDPOINT_WORDS}},
    // The soc descriptor is drawn with the Quasar mesh origin at (1, 1), where this model's topology places it.
    .package_offset_x = 0,
    .package_offset_y = 0,
};

}  // namespace tt::umd::att
