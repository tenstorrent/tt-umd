// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "tt-umd/types/xy_pair.hpp"

/**
 * Experimental, outside the base API, until tenstorrent/tt-umd#3576 settles how a chiplet package is
 * described. The layout of a Grendel chiplet package: which chiplets it holds, which descriptor cores
 * belong to each, and how its DRAM chiplets' D2D ports are wired.
 */
namespace tt::umd {

class SocArchDescriptor;

/**
 * The role of a chiplet in a package. In the packages tt-umd knows, the DRAM chiplet is a Mimir and the
 * ethernet chiplet a Keraunos (Peripheral I/O chiplet).
 */
enum class ChipletKind { QUASAR, DRAM, ETHERNET };

/** One D2D port of a DRAM chiplet and what is connected to it. */
struct D2dLink {
    uint32_t d2d;  // port number on this DRAM chiplet
    ChipletKind peer;
    uint32_t peer_instance;
    uint32_t peer_d2d;  // port number on the peer
};

struct DramChipletInfo {
    uint32_t instance;              // instance number of this DRAM chiplet in the package
    uint32_t dram_channel;          // index of its channel in the descriptor
    tt_xy_pair smc;                 // handle
    std::array<tt_xy_pair, 2> cce;  // handles of CCE0, CCE1
    std::vector<D2dLink> links;     // the D2D ports with a live connection
};

/** A CCE of the ethernet chiplet. */
struct EthernetChipletCce {
    tt_xy_pair core;
    uint32_t hsio;
    uint32_t cce;
};

struct EthernetChipletInfo {
    std::vector<EthernetChipletCce> cces;  // same order as the descriptor's eth list
};

struct PackageLayout {
    std::vector<DramChipletInfo> dram_chiplets;  // ordered by instance
    std::optional<EthernetChipletInfo> ethernet_chiplet;

    /** (index in dram_chiplets, cce) of a DRAM chiplet CCE handle; nullopt when @p handle is not one. */
    std::optional<std::pair<uint32_t, uint32_t>> dram_chiplet_cce_at(tt_xy_pair handle) const;

    /** nullptr when @p handle is not an ethernet chiplet CCE. */
    const EthernetChipletCce* ethernet_chiplet_cce_at(tt_xy_pair handle) const;

    /** True when the descriptor is not a chiplet package. */
    bool empty() const;
};

/**
 * The layout of @p descriptor's `package`, or an empty layout when it names none. The only producer
 * until discovery replaces it (tenstorrent/tt-umd#3576).
 * @throws error::RuntimeError if the package name is unknown or the descriptor's core lists do not
 *         classify as that package.
 */
PackageLayout derive_package_layout(const SocArchDescriptor& descriptor);

}  // namespace tt::umd
