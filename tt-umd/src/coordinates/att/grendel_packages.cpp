// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "coordinates/att/grendel_packages.hpp"

#include <fmt/format.h>

#include <string>

#include "tt-umd/coordinates/att/configs/grendel_chiplet_att_map.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd::att {

namespace {

constexpr PackageBus MIMIR_1X1_BUSES[] = {
    {ChipletKind::MIMIR, 0, "m0"},
};

constexpr PackageBus MIMIR_2X_BUSES[] = {
    {ChipletKind::MIMIR, 0, "m0"},
    {ChipletKind::MIMIR, 1, "m1"},
};

constexpr PackageBus MMK_BUSES[] = {
    {ChipletKind::MIMIR, 0, "m0"},
    {ChipletKind::MIMIR, 1, "m1"},
    {ChipletKind::KERAUNOS, 0, "k0"},
};

// Mimir config apertures, Keraunos, Mimir CCE SRAM, Mimir GDDR.
constexpr DecodeRange GRENDEL_CHIPLET_DECODE[] = {
    {0x0, 0x1000'0000, ChipletKind::MIMIR, 27, 1, 0x0, 0x7FF'FFFF},
    {0x2000'0000, 0x2000'0000, ChipletKind::KERAUNOS, 0, 0, 0x2000'0000, 0x1FFF'FFFF},
    {0x4000'0000, 0x100'0000, ChipletKind::MIMIR, 23, 1, 0x4000'0000, 0x7F'FFFF},
    {0x8'0000'0000, 0x8'0000'0000, ChipletKind::MIMIR, 34, 1, 0x8'0000'0000, 0x1'FFFF'FFFF},
};

// M0 D2D1 to M1 D2D0, both directions.
constexpr PackageD2dLink MIMIR_2X_D2D_LINKS[] = {
    {0, 1, ChipletKind::MIMIR, 1, 0},
    {1, 0, ChipletKind::MIMIR, 0, 1},
};

// As mimir_2x, plus M1 D2D1 to Keraunos D2D2. M0 D2D0 is not connected.
constexpr PackageD2dLink MMK_D2D_LINKS[] = {
    {0, 1, ChipletKind::MIMIR, 1, 0},
    {1, 0, ChipletKind::MIMIR, 0, 1},
    {1, 1, ChipletKind::KERAUNOS, 0, 2},
};

constexpr PackageMaps PACKAGES[] = {
    {
        .name = "mimir_1x1",
        .spa = &GRENDEL_CHIPLET_SPA_MAP,
        .chiplet_local = &GRENDEL_CHIPLET_LOCAL_MAP,
        .buses = MIMIR_1X1_BUSES,
        .decode = GRENDEL_CHIPLET_DECODE,
        .dram_cce_rows_per_mimir = 2,
        .eth_cce_rows_per_hsio = 0,
        .d2d_links = {},
    },
    {
        .name = "mimir_2x",
        .spa = &GRENDEL_CHIPLET_SPA_MAP,
        .chiplet_local = &GRENDEL_CHIPLET_LOCAL_MAP,
        .buses = MIMIR_2X_BUSES,
        .decode = GRENDEL_CHIPLET_DECODE,
        .dram_cce_rows_per_mimir = 2,
        .eth_cce_rows_per_hsio = 0,
        .d2d_links = MIMIR_2X_D2D_LINKS,
    },
    {
        .name = "mmk",
        .spa = &GRENDEL_CHIPLET_SPA_MAP,
        .chiplet_local = &GRENDEL_CHIPLET_LOCAL_MAP,
        .buses = MMK_BUSES,
        .decode = GRENDEL_CHIPLET_DECODE,
        .dram_cce_rows_per_mimir = 2,
        .eth_cce_rows_per_hsio = 4,
        .d2d_links = MMK_D2D_LINKS,
    },
};

}  // namespace

const PackageMaps& find_package_maps(const std::string& name) {
    std::string known;
    for (const PackageMaps& package : PACKAGES) {
        if (name == package.name) {
            return package;
        }
        known += known.empty() ? package.name : fmt::format(", {}", package.name);
    }
    UMD_THROW(error::RuntimeError, fmt::format("Unknown package '{}'; known packages: {}.", name, known));
}

ChipletAddress decode_flat_address(const PackageMaps& package, uint64_t flat) {
    for (uint32_t i = 0; i < package.decode.size(); ++i) {
        const DecodeRange& range = package.decode[i];
        if (flat < range.flat_base || flat - range.flat_base >= range.flat_size) {
            continue;
        }
        const uint64_t offset = flat - range.flat_base;
        return ChipletAddress{
            .chiplet = range.chiplet,
            .instance = static_cast<uint32_t>((offset >> range.instance_shift) & range.instance_mask),
            .local_address = range.local_base + (offset & range.local_mask),
        };
    }
    UMD_THROW(
        error::RuntimeError,
        fmt::format("Flat address {:#x} is in no decode range of package '{}'.", flat, package.name));
}

}  // namespace tt::umd::att
