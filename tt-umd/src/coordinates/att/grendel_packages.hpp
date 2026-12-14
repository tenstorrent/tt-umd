// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <string>

#include "tt-umd/coordinates/att/att_map.hpp"
#include "tt-umd/package_layout.hpp"

/**
 * Registry of the Grendel chiplet packages a descriptor's `package` key names. Everything a package
 * name fixes is data in its entry, so no code branches on the name. Discovery replaces the registry
 * (tenstorrent/tt-umd#3576).
 */
namespace tt::umd::att {

/** One chiplet bus of a package. */
struct PackageBus {
    ChipletKind chiplet;
    uint32_t instance;
    const char* emu_axi_id;
};

/**
 * Flat range [flat_base, flat_base + flat_size) of the chiplet-local encoding. The chiplet instance is
 * ((addr - flat_base) >> instance_shift) & instance_mask; the chiplet-local address is
 * local_base + ((addr - flat_base) & local_mask).
 */
struct DecodeRange {
    uint64_t flat_base;
    uint64_t flat_size;
    ChipletKind chiplet;
    uint32_t instance_shift;
    uint32_t instance_mask;
    uint64_t local_base;
    uint64_t local_mask;
};

/** A live D2D connection of DRAM chiplet @p dram_chiplet_instance's port @p d2d. */
struct PackageD2dLink {
    uint32_t dram_chiplet_instance;
    uint32_t d2d;
    ChipletKind peer;
    uint32_t peer_instance;
    uint32_t peer_d2d;
};

struct PackageMaps {
    const char* name;                         // the descriptor's `package` value
    const MapData* chiplet_local;             // chiplet-local table; null if the package has none
    Table<PackageBus> buses;                  // the chiplet set and the bus order
    Table<DecodeRange> decode;                // decode of the chiplet-local encoding
    uint32_t dram_cce_rows_per_dram_chiplet;  // DRAM_CCE_L1 rows per DRAM chiplet in the chiplet-local table
    uint32_t eth_cce_rows_per_hsio;           // ETH_CCE_CTRL rows per HSIO tile; 0 when there is no ethernet chiplet
    Table<PackageD2dLink> d2d_links;          // live D2D connections of its DRAM chiplets
};

/** @throws error::RuntimeError listing the known names when @p name is unknown. */
const PackageMaps& find_package_maps(const std::string& name);

struct ChipletAddress {
    ChipletKind chiplet;
    uint32_t instance;
    uint64_t local_address;
};

/**
 * Decodes a flat address of @p package's chiplet-local encoding with its decode ranges.
 * @throws error::RuntimeError printing @p flat when it is in no range.
 */
ChipletAddress decode_flat_address(const PackageMaps& package, uint64_t flat);

}  // namespace tt::umd::att

namespace tt::umd {

/** The name of a chiplet kind as error messages spell it: "DRAM chiplet", "ethernet chiplet", "Quasar". */
const char* chiplet_name(ChipletKind kind);

/**
 * The layout of @p descriptor classified as @p package, whatever the descriptor's `package` key says.
 * The public derive_package_layout calls it with the entry the key names.
 * @throws error::RuntimeError naming the package, and the handle, channel or key, when the descriptor
 *         does not classify as @p package.
 */
PackageLayout derive_package_layout(const SocArchDescriptor& descriptor, const att::PackageMaps& package);

}  // namespace tt::umd
