// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd/package_layout.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "coordinates/att/grendel_packages.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

std::optional<std::pair<uint32_t, uint32_t>> PackageLayout::mimir_cce_at(tt_xy_pair handle) const {
    for (uint32_t index = 0; index < mimirs.size(); ++index) {
        for (uint32_t cce = 0; cce < mimirs[index].cce.size(); ++cce) {
            if (mimirs[index].cce[cce] == handle) {
                return std::make_pair(index, cce);
            }
        }
    }
    return std::nullopt;
}

const EthernetChipletCce* PackageLayout::ethernet_chiplet_cce_at(tt_xy_pair handle) const {
    if (!ethernet_chiplet.has_value()) {
        return nullptr;
    }
    for (const EthernetChipletCce& cce : ethernet_chiplet->cces) {
        if (cce.core == handle) {
            return &cce;
        }
    }
    return nullptr;
}

bool PackageLayout::empty() const { return mimirs.empty() && !ethernet_chiplet.has_value(); }

PackageLayout derive_package_layout(const SocArchDescriptor& descriptor) {
    const std::optional<std::string> name = descriptor.get_package_name();
    if (!name.has_value()) {
        return {};
    }
    return derive_package_layout(descriptor, att::find_package_maps(*name));
}

const char* chiplet_name(ChipletKind kind) {
    switch (kind) {
        case ChipletKind::QUASAR:
            return "Quasar";
        case ChipletKind::MIMIR:
            return "Mimir";
        case ChipletKind::KERAUNOS:
            return "Keraunos";
    }
    return "unknown chiplet";
}

namespace {

std::string handle_str(tt_xy_pair handle) { return fmt::format("({}, {})", handle.x, handle.y); }

std::string list_str(const std::vector<uint32_t>& values) {
    std::string text;
    for (uint32_t value : values) {
        text += text.empty() ? fmt::format("{}", value) : fmt::format(", {}", value);
    }
    return "[" + text + "]";
}

/**
 * The row of @p handle in @p role of @p map, or nullopt when the role has none. Must find the row
 * EndpointResolver::resolve finds: it packs the coordinate as the EndpointResolver constructor's
 * selector lookup does (pack_coord in att_resolver.cpp, after package_offset_x/y), which is private.
 */
std::optional<uint32_t> row_of(const att::MapData& map, att::WindowClass role, tt_xy_pair handle) {
    const att::Table<uint16_t>& words = map.endpoint_words[static_cast<size_t>(role)];
    const uint32_t x = static_cast<uint32_t>(handle.x) + map.package_offset_x;
    const uint32_t y = static_cast<uint32_t>(handle.y) + map.package_offset_y;
    // An endpoint word packs a six-bit x and y; a coordinate outside that range has no row.
    if (x >= 64 || y >= 64) {
        return std::nullopt;
    }
    const uint16_t word = static_cast<uint16_t>((y << 6) | x);
    for (uint32_t row = 0; row < words.size(); ++row) {
        if (words[row] == word) {
            return row;
        }
    }
    return std::nullopt;
}

bool has_bus(const att::PackageMaps& package, ChipletKind chiplet, uint32_t instance) {
    for (uint32_t i = 0; i < package.buses.size(); ++i) {
        if (package.buses[i].chiplet == chiplet && package.buses[i].instance == instance) {
            return true;
        }
    }
    return false;
}

}  // namespace

// Checks run in this order, so the first one that fails names the error: the entry has a chiplet-local
// table; each dram channel is one Mimir; the Mimirs and the eth list match the entry's buses; each eth core
// is a Keraunos CCE; each Mimir has one SMC; each D2D link of the entry joins chiplets of the layout.
PackageLayout derive_package_layout(const SocArchDescriptor& descriptor, const att::PackageMaps& package) {
    const std::string name = package.name;

    if (package.chiplet_local == nullptr) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format("Package '{}' has no chiplet-local address table, which its layout is derived from.", name));
    }
    const att::MapData& table = *package.chiplet_local;

    PackageLayout layout;

    const uint32_t rows_per_mimir = package.dram_cce_rows_per_mimir;
    if (rows_per_mimir == 0) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format("Package '{}' has no DRAM_CCE_L1 rows per Mimir, which its layout is derived from.", name));
    }

    // Channel i is Mimir k when its entries are DRAM_CCE_L1 rows n k and n k + 1, in that order.
    const std::vector<std::vector<tt_xy_pair>>& channels = descriptor.get_dram_cores();
    for (uint32_t channel = 0; channel < channels.size(); ++channel) {
        const std::vector<tt_xy_pair>& entries = channels[channel];
        std::optional<uint32_t> first;
        std::optional<uint32_t> second;
        if (entries.size() == 2) {
            first = row_of(table, att::WindowClass::DRAM_CCE_L1, entries[0]);
            second = row_of(table, att::WindowClass::DRAM_CCE_L1, entries[1]);
        }
        if (!first.has_value() || !second.has_value() || *first % rows_per_mimir != 0 || *second != *first + 1) {
            std::string handles;
            for (const tt_xy_pair& entry : entries) {
                handles += handles.empty() ? handle_str(entry) : ", " + handle_str(entry);
            }
            UMD_THROW(
                error::RuntimeError,
                fmt::format(
                    "Package '{}': dram channel {} [{}] is not one Mimir; expected two DRAM_CCE_L1 rows {} k and "
                    "{} k + 1 of one Mimir k, in CCE order.",
                    name,
                    channel,
                    handles,
                    rows_per_mimir,
                    rows_per_mimir));
        }
        MimirInfo mimir{};
        mimir.instance = *first / rows_per_mimir;
        mimir.dram_channel = channel;
        mimir.cce = {entries[0], entries[1]};
        layout.mimirs.push_back(mimir);
    }
    std::sort(layout.mimirs.begin(), layout.mimirs.end(), [](const MimirInfo& a, const MimirInfo& b) {
        return a.instance < b.instance;
    });

    // The entry's bus list fixes the chiplet set.
    std::vector<uint32_t> expected_mimirs;
    bool has_keraunos_bus = false;
    for (uint32_t i = 0; i < package.buses.size(); ++i) {
        if (package.buses[i].chiplet == ChipletKind::MIMIR) {
            expected_mimirs.push_back(package.buses[i].instance);
        } else if (package.buses[i].chiplet == ChipletKind::KERAUNOS) {
            has_keraunos_bus = true;
        }
    }
    std::sort(expected_mimirs.begin(), expected_mimirs.end());
    std::vector<uint32_t> found_mimirs;
    for (const MimirInfo& mimir : layout.mimirs) {
        found_mimirs.push_back(mimir.instance);
    }
    if (found_mimirs != expected_mimirs) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format(
                "Package '{}': key 'dram' does not match the package; expected Mimir instances {}, found {}.",
                name,
                list_str(expected_mimirs),
                list_str(found_mimirs)));
    }
    const std::vector<tt_xy_pair>& eth_cores = descriptor.get_eth_cores();
    if (eth_cores.empty() == has_keraunos_bus) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format(
                "Package '{}': key 'eth' does not match the package; expected {}, found {} eth cores.",
                name,
                has_keraunos_bus ? "the Keraunos CCEs" : "no eth cores",
                eth_cores.size()));
    }

    // An eth core at ETH_CCE_CTRL row r is CCE r % m of HSIO tile r / m.
    if (has_keraunos_bus) {
        const uint32_t rows_per_hsio = package.eth_cce_rows_per_hsio;
        if (rows_per_hsio == 0) {
            UMD_THROW(
                error::RuntimeError,
                fmt::format("Package '{}' has a Keraunos bus but no ETH_CCE_CTRL rows per HSIO tile.", name));
        }
        EthernetChipletInfo ethernet_chiplet;
        for (const tt_xy_pair& core : eth_cores) {
            const std::optional<uint32_t> row = row_of(table, att::WindowClass::ETH_CCE_CTRL, core);
            if (!row.has_value()) {
                UMD_THROW(
                    error::RuntimeError,
                    fmt::format(
                        "Package '{}': eth core {} has no ETH_CCE_CTRL row in the chiplet-local table, so it is "
                        "no Keraunos CCE.",
                        name,
                        handle_str(core)));
            }
            ethernet_chiplet.cces.push_back({core, *row / rows_per_hsio, *row % rows_per_hsio});
        }
        layout.ethernet_chiplet = std::move(ethernet_chiplet);
    }

    // Each Mimir has exactly one smc handle at its FULL_TILE row; other smc handles are ignored.
    const std::vector<tt_xy_pair>& smc_cores = descriptor.get_firmware_cores();
    for (MimirInfo& mimir : layout.mimirs) {
        std::vector<tt_xy_pair> bound;
        for (const tt_xy_pair& smc : smc_cores) {
            if (row_of(table, att::WindowClass::FULL_TILE, smc) == mimir.instance) {
                bound.push_back(smc);
            }
        }
        if (bound.size() != 1) {
            std::string handles;
            for (const tt_xy_pair& smc : bound) {
                handles += handles.empty() ? handle_str(smc) : ", " + handle_str(smc);
            }
            UMD_THROW(
                error::RuntimeError,
                fmt::format(
                    "Package '{}': Mimir {} (dram channel {}) needs exactly one 'smc' handle at FULL_TILE row {}; "
                    "found {} [{}].",
                    name,
                    mimir.instance,
                    mimir.dram_channel,
                    mimir.instance,
                    bound.size(),
                    handles));
        }
        mimir.smc = bound.front();
    }

    // D2D links come from the entry; each must join chiplets the layout contains.
    for (uint32_t i = 0; i < package.d2d_links.size(); ++i) {
        const att::PackageD2dLink& link = package.d2d_links[i];
        const auto mimir = std::find_if(layout.mimirs.begin(), layout.mimirs.end(), [&](const MimirInfo& m) {
            return m.instance == link.mimir_instance;
        });
        bool peer_present = false;
        if (link.peer == ChipletKind::MIMIR) {
            peer_present = std::any_of(layout.mimirs.begin(), layout.mimirs.end(), [&](const MimirInfo& m) {
                return m.instance == link.peer_instance;
            });
        } else if (link.peer == ChipletKind::KERAUNOS) {
            peer_present =
                layout.ethernet_chiplet.has_value() && has_bus(package, ChipletKind::KERAUNOS, link.peer_instance);
        }
        if (mimir == layout.mimirs.end() || !peer_present) {
            UMD_THROW(
                error::RuntimeError,
                fmt::format(
                    "Package '{}': D2D link Mimir {} D2D{} to {} {} D2D{} names a chiplet the layout does not "
                    "contain; expected Mimir instances {}{}.",
                    name,
                    link.mimir_instance,
                    link.d2d,
                    chiplet_name(link.peer),
                    link.peer_instance,
                    link.peer_d2d,
                    list_str(found_mimirs),
                    layout.ethernet_chiplet.has_value() ? " and a Keraunos" : ""));
        }
        mimir->links.push_back({link.d2d, link.peer, link.peer_instance, link.peer_d2d});
    }

    return layout;
}

}  // namespace tt::umd
