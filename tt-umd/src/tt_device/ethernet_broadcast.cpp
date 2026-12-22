// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd/tt_device/ethernet_broadcast.hpp"

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <algorithm>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <tt-logger/tt-logger.hpp>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "simulation/simulation_backend.hpp"
#include "tt-umd/arch/wormhole_implementation.hpp"
#include "tt-umd/simulation/simulation_server_protocol.hpp"
#include "tt-umd/tt_device/remote_communication.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

// TTSim's Wormhole Ethernet base firmware (ttsim fw/eth/eth_fw.c) differs between releases. Up to v1.17 it ignores the
// broadcast header and writes the whole Tensix grid of the gateway chip and of each chip it tunnels to. From v1.18.0
// it honors the header but aborts the simulation on a translated broadcast whose rows reach a targeted chip's harvested
// rows, which EthernetBroadcast cannot tell. So behind it only a NOC0 broadcast to every chip and precisely the Tensix
// grid is delivered exactly: releases that ignore the header write exactly that, and those that honor it accept it.
static bool delivers_only_whole_tensix_grid_broadcasts(TTDevice& gateway) {
    const std::optional<SimulationBackend::DeviceConnection> connection =
        simulation_backend().get_device_connection(gateway);
    return connection.has_value() && connection->backend == SimulationBackendType::TTSIM;
}

static bool tensix_or_eth_in_broadcast(const std::set<size_t>& cols_to_exclude) {
    bool found_tensix_or_eth = false;
    for (const auto& col : wormhole::T6_X_LOCATIONS) {
        found_tensix_or_eth |= (cols_to_exclude.find(col) == cols_to_exclude.end());
    }
    return found_tensix_or_eth;
}

static bool valid_tensix_broadcast_grid(
    const std::set<size_t>& rows_to_exclude, const std::set<size_t>& cols_to_exclude) {
    bool t6_bcast_rows_complete = true;
    bool t6_bcast_rows_empty = true;

    for (const auto& row : wormhole::T6_Y_LOCATIONS) {
        t6_bcast_rows_complete &= (rows_to_exclude.find(row) == rows_to_exclude.end());
        t6_bcast_rows_empty &= (rows_to_exclude.find(row) != rows_to_exclude.end());
    }
    return t6_bcast_rows_complete || t6_bcast_rows_empty;
}

EthernetBroadcast::EthernetBroadcast(
    const std::unordered_map<ChipId, EthCoord>& chip_locations,
    const std::unordered_map<ChipId, ChipId>& chip_to_mmio_chip,
    const std::unordered_map<ChipId, RemoteCommunication*>& mmio_remote_comms) :
    chip_locations_(chip_locations), chip_to_mmio_chip_(chip_to_mmio_chip), mmio_remote_comms_(mmio_remote_comms) {}

// Note that the structures don't rely in any way on ChipIds being correct, the important thing is to pass the
// correct EthCoord for the remote chip.
EthernetBroadcast::EthernetBroadcast(RemoteCommunication* mmio_remote_comms) :
    EthernetBroadcast(
        std::unordered_map<ChipId, EthCoord>{{0, mmio_remote_comms->get_target_eth_coord().value()}},
        std::unordered_map<ChipId, ChipId>{{0, 0}},
        std::unordered_map<ChipId, RemoteCommunication*>{{0, mmio_remote_comms}}) {
    single_remote_chip_ = true;
}

void EthernetBroadcast::refresh(
    const std::unordered_map<ChipId, EthCoord>& chip_locations,
    const std::unordered_map<ChipId, ChipId>& chip_to_mmio_chip,
    const std::unordered_map<ChipId, RemoteCommunication*>& mmio_remote_comms) {
    chip_locations_ = chip_locations;
    chip_to_mmio_chip_ = chip_to_mmio_chip;
    mmio_remote_comms_ = mmio_remote_comms;
    bcast_header_cache_.clear();
}

std::unordered_map<ChipId, std::vector<std::vector<int>>>& EthernetBroadcast::get_ethernet_broadcast_headers(
    const std::set<ChipId>& chips_to_exclude) {
    // Generate headers for Ethernet Broadcast (WH) only. Each header corresponds to a unique broadcast "grid".
    if (bcast_header_cache_.find(chips_to_exclude) == bcast_header_cache_.end()) {
        bcast_header_cache_[chips_to_exclude] = {};
        std::unordered_map<ChipId, std::unordered_map<ChipId, std::vector<int>>>
            broadcast_mask_for_target_chips_per_group = {};
        std::map<std::vector<int>, std::tuple<ChipId, std::vector<int>>> broadcast_header_union_per_group = {};

        // 1st level grouping: Group broadcasts based on the MMIO chip they must go through
        // Nebula + Galaxy Topology assumption: Disjoint sets can only be present in the first shelf, with each
        // set connected to host through its closest MMIO chip For the first shelf, pass broadcasts to specific
        // chips through their closest MMIO chip All other shelves are fully connected galaxy grids. These are
        // connected to all MMIO devices. Use any (or the first) MMIO device in the list.
        for (const auto& [chip, closest_mmio_chip] : chip_to_mmio_chip_) {
            if (chips_to_exclude.find(chip) == chips_to_exclude.end()) {
                // Get shelf local physical chip id included in broadcast.
                EthCoord eth_coords = chip_locations_.at(chip);
                // Legacy way of calculating the chip's place in the grid, dating back from older Galaxy
                // configurations.
                ChipId physical_chip_id = 8 * eth_coords.x + eth_coords.y;
                // Rack word to be set in header.
                uint32_t rack_word = eth_coords.rack >> 2;
                // Rack byte to be set in header.
                uint32_t rack_byte = eth_coords.rack % 4;

                if (broadcast_mask_for_target_chips_per_group.find(closest_mmio_chip) ==
                    broadcast_mask_for_target_chips_per_group.end()) {
                    broadcast_mask_for_target_chips_per_group.insert({closest_mmio_chip, {}});
                }
                // For each target physical chip id (local to a shelf), generate headers based on all racks and shelves
                // that contain this physical id.
                if (broadcast_mask_for_target_chips_per_group.at(closest_mmio_chip).find(physical_chip_id) ==
                    broadcast_mask_for_target_chips_per_group.at(closest_mmio_chip).end()) {
                    // Target seen for the first time.
                    std::vector<int> broadcast_mask(8, 0);
                    broadcast_mask.at(rack_word) |= (1 << eth_coords.shelf) << rack_byte;
                    broadcast_mask.at(3) |= 1 << physical_chip_id;
                    broadcast_mask_for_target_chips_per_group.at(closest_mmio_chip)
                        .insert({physical_chip_id, broadcast_mask});

                } else {
                    // Target was seen before -> include curr rack and shelf in header.
                    broadcast_mask_for_target_chips_per_group.at(closest_mmio_chip)
                        .at(physical_chip_id)
                        .at(rack_word) |= static_cast<uint32_t>(1 << eth_coords.shelf) << rack_byte;
                }
            }
        }
        // 2nd level grouping: For each MMIO group, further group the chips based on their rack and shelf headers. The
        // number of groups after this step represent the final set of broadcast grids.
        for (auto& mmio_group : broadcast_mask_for_target_chips_per_group) {
            for (auto& chip : mmio_group.second) {
                // Generate a hash for this MMIO Chip + Rack + Shelf group.
                std::vector<int> header_hash = {
                    mmio_group.first, chip.second.at(0), chip.second.at(1), chip.second.at(2)};
                if (broadcast_header_union_per_group.find(header_hash) == broadcast_header_union_per_group.end()) {
                    broadcast_header_union_per_group.insert(
                        {header_hash, std::make_tuple(mmio_group.first, chip.second)});
                } else {
                    // If group found, update chip header entry.
                    std::get<1>(broadcast_header_union_per_group.at(header_hash)).at(3) |= chip.second.at(3);
                }
            }
        }
        // Get all broadcast headers per MMIO group.
        for (const auto& header : broadcast_header_union_per_group) {
            ChipId mmio_chip = std::get<0>(header.second);
            if (bcast_header_cache_[chips_to_exclude].find(mmio_chip) == bcast_header_cache_[chips_to_exclude].end()) {
                bcast_header_cache_[chips_to_exclude].insert({mmio_chip, {}});
            }
            bcast_header_cache_[chips_to_exclude].at(mmio_chip).push_back(std::get<1>(header.second));
        }
        // Invert headers (FW convention).
        for (auto& bcast_group : bcast_header_cache_[chips_to_exclude]) {
            for (auto& header : bcast_group.second) {
                int header_idx = 0;
                for (auto& header_entry : header) {
                    if (header_idx == 4) {
                        break;
                    }
                    header_entry = ~header_entry;
                    header_idx++;
                }
            }
        }
    }
    return bcast_header_cache_[chips_to_exclude];
}

void EthernetBroadcast::ethernet_broadcast_write(
    const void* mem_ptr,
    size_t size_in_bytes,
    uint64_t address,
    const std::set<ChipId>& chips_to_exclude,
    const std::set<size_t>& rows_to_exclude,
    std::set<size_t>& cols_to_exclude,
    bool use_translated_coords) {
    // Broadcast through ERISC core supported.
    std::unordered_map<ChipId, std::vector<std::vector<int>>>& broadcast_headers =
        get_ethernet_broadcast_headers(chips_to_exclude);
    // Apply row and column exclusion mask explictly. Placing this here if we want to cache the higher level
    // broadcast headers on future/
    std::uint32_t row_exclusion_mask = 0;
    std::uint32_t col_exclusion_mask = 0;
    for (const auto& row : rows_to_exclude) {
        row_exclusion_mask |= 1 << row;
    }

    for (const auto& col : cols_to_exclude) {
        col_exclusion_mask |= 1 << (16 + col);
    }
    // Write broadcast block to device.
    for (auto& mmio_group : broadcast_headers) {
        for (auto& header : mmio_group.second) {
            header.at(4) = use_translated_coords * 0x8000;  // Reset row/col exclusion masks
            header.at(4) |= row_exclusion_mask;
            header.at(4) |= col_exclusion_mask;
            log_trace(
                LogUMD,
                "EthernetBroadcast: mmio_chip={} header[4]={:#010x} (row_mask={:#014b} col_mask={:#012b} "
                "translated_bit={}), full header: {}",
                mmio_group.first,
                static_cast<uint32_t>(header.at(4)),
                static_cast<uint32_t>(header.at(4)) & 0x7FFF,
                (static_cast<uint32_t>(header.at(4)) >> 16) & 0x3FF,
                (static_cast<uint32_t>(header.at(4)) & 0x8000) ? 1 : 0,
                fmt::join(header, ", "));
            // RemoteCommunication sizes are 32-bit, which is more than a single ethernet broadcast can carry.
            mmio_remote_comms_.at(mmio_group.first)
                ->broadcast_to_non_mmio(
                    mem_ptr,
                    address,
                    static_cast<uint32_t>(size_in_bytes),
                    header,
                    get_selected_noc_id(),
                    get_selected_noc_id());
        }
    }
}

void EthernetBroadcast::adjust_coordinates_for_ethernet_broadcast(
    const std::set<size_t>& rows_to_exclude,
    const std::set<size_t>& columns_to_exclude,
    bool use_translated_coords,
    std::set<size_t>& rows_to_exclude_virtual,
    std::set<size_t>& cols_to_exclude_virtual) {
    if (use_translated_coords) {
        const size_t translated_row_end =
            wormhole::translated_coordinate_start_y + wormhole::TRANSLATED_TO_VIRTUAL_Y.size();
        const size_t translated_col_end =
            wormhole::translated_coordinate_start_x + wormhole::TRANSLATED_TO_VIRTUAL_X.size();
        for (const auto& row : rows_to_exclude) {
            UMD_ASSERT(
                row >= wormhole::translated_coordinate_start_y && row < translated_row_end,
                error::RuntimeError,
                fmt::format(
                    "Row {} must be in translated coordinate space [{}, {}).",
                    row,
                    wormhole::translated_coordinate_start_y,
                    translated_row_end));
        }
        for (const auto& col : columns_to_exclude) {
            UMD_ASSERT(
                col >= wormhole::translated_coordinate_start_x && col < translated_col_end,
                error::RuntimeError,
                fmt::format(
                    "Col {} must be in translated coordinate space [{}, {}).",
                    col,
                    wormhole::translated_coordinate_start_x,
                    translated_col_end));
        }
    } else {
        for (const auto& row : rows_to_exclude) {
            UMD_ASSERT(
                row < wormhole::translated_coordinate_start_y,
                error::RuntimeError,
                fmt::format(
                    "Row {} must be in NOC0 coordinate space (< {}).", row, wormhole::translated_coordinate_start_y));
        }
        for (const auto& col : columns_to_exclude) {
            UMD_ASSERT(
                col < wormhole::translated_coordinate_start_x,
                error::RuntimeError,
                fmt::format(
                    "Col {} must be in NOC0 coordinate space (< {}).", col, wormhole::translated_coordinate_start_x));
        }
    }

    for (const auto& row : rows_to_exclude) {
        rows_to_exclude_virtual.insert(
            use_translated_coords ? wormhole::TRANSLATED_TO_VIRTUAL_Y.at(row - wormhole::translated_coordinate_start_y)
                                  : row);
    }

    for (const auto& col : columns_to_exclude) {
        cols_to_exclude_virtual.insert(
            use_translated_coords ? wormhole::TRANSLATED_TO_VIRTUAL_X.at(col - wormhole::translated_coordinate_start_x)
                                  : col);
    }
}

bool EthernetBroadcast::firmware_delivers_exactly(
    const std::set<ChipId>& chips_to_exclude,
    const std::set<size_t>& rows_to_exclude_virtual,
    const std::set<size_t>& cols_to_exclude_virtual,
    bool use_translated_coords) const {
    const bool limited_to_whole_tensix_grid =
        std::any_of(mmio_remote_comms_.begin(), mmio_remote_comms_.end(), [](const auto& gateway) {
            return delivers_only_whole_tensix_grid_broadcasts(*gateway.second->get_local_device());
        });
    if (!limited_to_whole_tensix_grid) {
        return true;
    }
    // The header names chips by their Ethernet coordinates, so a cluster whose chips report the same coordinates (wh_x8
    // on TTSim v1.19.0) cannot have each of them named: the firmware then leaves one unwritten without aborting.
    std::set<EthCoord> distinct_locations;
    for (const auto& [chip, location] : chip_locations_) {
        distinct_locations.insert(location);
    }
    const bool chips_named_apart = distinct_locations.size() == chip_locations_.size();
    // The non-Tensix rows and columns of the Wormhole grid in virtual coordinates.
    const std::set<size_t> non_tensix_rows = {0, 6};
    const std::set<size_t> non_tensix_cols = {0, 5};
    return chips_named_apart && !use_translated_coords && !single_remote_chip_ && chips_to_exclude.empty() &&
           rows_to_exclude_virtual == non_tensix_rows && cols_to_exclude_virtual == non_tensix_cols;
}

void EthernetBroadcast::broadcast_write_to_cluster(
    const void* mem_ptr,
    size_t size_in_bytes,
    uint64_t address,
    const std::set<ChipId>& chips_to_exclude,
    std::set<size_t>& rows_to_exclude,
    std::set<size_t>& columns_to_exclude,
    bool use_translated_coords) {
    const bool delivered = try_broadcast_write_to_cluster(
        mem_ptr, size_in_bytes, address, chips_to_exclude, rows_to_exclude, columns_to_exclude, use_translated_coords);
    UMD_ASSERT(
        delivered,
        error::RuntimeError,
        "The Ethernet firmware of the gateway chips cannot deliver this broadcast to exactly the requested chips and "
        "cores.");
}

bool EthernetBroadcast::try_broadcast_write_to_cluster(
    const void* mem_ptr,
    size_t size_in_bytes,
    uint64_t address,
    const std::set<ChipId>& chips_to_exclude,
    std::set<size_t>& rows_to_exclude,
    std::set<size_t>& columns_to_exclude,
    bool use_translated_coords) {
    // The single-remote variant synthesizes a target with ChipId 0, so excluding any chip here (including 0)
    // would silently turn the broadcast into a no-op. Enforce the documented "chips_to_exclude must be empty"
    // contract rather than letting it misbehave silently.
    UMD_ASSERT(
        !single_remote_chip_ || chips_to_exclude.empty(),
        error::RuntimeError,
        "chips_to_exclude must be empty when EthernetBroadcast is constructed for a single remote chip.");

    std::set<size_t> rows_to_exclude_virtual;
    std::set<size_t> cols_to_exclude_virtual;
    adjust_coordinates_for_ethernet_broadcast(
        rows_to_exclude, columns_to_exclude, use_translated_coords, rows_to_exclude_virtual, cols_to_exclude_virtual);

    // Every request is validated before deciding who delivers it, so a cluster behind any firmware refuses the same
    // requests.
    const bool dram_columns_in_broadcast = cols_to_exclude_virtual.find(0) == cols_to_exclude_virtual.end() or
                                           cols_to_exclude_virtual.find(5) == cols_to_exclude_virtual.end();
    if (dram_columns_in_broadcast) {
        UMD_ASSERT(
            !tensix_or_eth_in_broadcast(cols_to_exclude_virtual),
            error::RuntimeError,
            "Cannot broadcast to tensix/ethernet and DRAM simultaneously on Wormhole.");
    } else {
        UMD_ASSERT(
            use_translated_coords || valid_tensix_broadcast_grid(rows_to_exclude_virtual, cols_to_exclude_virtual),
            error::RuntimeError,
            "Must broadcast to all tensix rows when using noc0 coordinates.");
    }

    if (!firmware_delivers_exactly(
            chips_to_exclude, rows_to_exclude_virtual, cols_to_exclude_virtual, use_translated_coords)) {
        log_debug(LogUMD, "EthernetBroadcast: the Ethernet firmware cannot deliver this broadcast exactly.");
        return false;
    }

    if (dram_columns_in_broadcast) {
        if (cols_to_exclude_virtual.find(0) == cols_to_exclude_virtual.end()) {
            // When broadcast includes column zero Exclude PCIe, ARC and router cores from broadcast explictly,
            // since writing to these is unsafe ERISC FW does not exclude these.
            std::set<size_t> unsafe_rows = {2, 3, 4, 8, 9, 10};
            std::set<size_t> cols_to_exclude_for_col_0_bcast = cols_to_exclude_virtual;
            std::set<size_t> rows_to_exclude_for_col_0_bcast = rows_to_exclude_virtual;
            cols_to_exclude_for_col_0_bcast.insert(5);
            rows_to_exclude_for_col_0_bcast.insert(unsafe_rows.begin(), unsafe_rows.end());
            ethernet_broadcast_write(
                mem_ptr,
                size_in_bytes,
                address,
                chips_to_exclude,
                rows_to_exclude_for_col_0_bcast,
                cols_to_exclude_for_col_0_bcast,
                false);
        }
        if (cols_to_exclude_virtual.find(5) == cols_to_exclude_virtual.end()) {
            std::set<size_t> cols_to_exclude_for_col_5_bcast = cols_to_exclude_virtual;
            cols_to_exclude_for_col_5_bcast.insert(0);
            ethernet_broadcast_write(
                mem_ptr,
                size_in_bytes,
                address,
                chips_to_exclude,
                rows_to_exclude_virtual,
                cols_to_exclude_for_col_5_bcast,
                false);
        }
    } else {
        ethernet_broadcast_write(
            mem_ptr,
            size_in_bytes,
            address,
            chips_to_exclude,
            rows_to_exclude_virtual,
            cols_to_exclude_virtual,
            use_translated_coords);
    }
    return true;
}

}  // namespace tt::umd
