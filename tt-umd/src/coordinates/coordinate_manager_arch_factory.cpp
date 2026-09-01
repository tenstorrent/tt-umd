// SPDX-FileCopyrightText: © 2024 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// The per-architecture choice of coordinate manager. An IP client with its own variant of an
// architecture provides its own file in place of this one.

#include <fmt/format.h>

#include <memory>
#include <vector>

#include "coordinates/blackhole_coordinate_manager.hpp"
#include "coordinates/quasar_coordinate_manager.hpp"
#include "coordinates/wormhole_coordinate_manager.hpp"
#include "tt-umd/arch/blackhole_implementation.hpp"
#include "tt-umd/arch/grendel_implementation.hpp"
#include "tt-umd/arch/wormhole_implementation.hpp"
#include "tt-umd/coordinates/coordinate_manager.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/utils/common.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

std::shared_ptr<CoordinateManager> CoordinateManager::create_coordinate_manager(
    tt::ARCH arch,
    const bool noc_translation_enabled,
    const HarvestingMasks harvesting_masks,
    const BoardType board_type,
    uint8_t asic_location) {
    switch (arch) {
        case tt::ARCH::WORMHOLE_B0:
            return create_coordinate_manager(
                arch,
                noc_translation_enabled,
                harvesting_masks,
                wormhole::TENSIX_GRID_SIZE,
                wormhole::TENSIX_CORES_NOC0,
                wormhole::DRAM_GRID_SIZE,
                flatten_vector(wormhole::DRAM_CORES_NOC0),
                wormhole::ETH_CORES_NOC0,
                wormhole::ARC_GRID_SIZE,
                wormhole::ARC_CORES_NOC0,
                wormhole::PCIE_GRID_SIZE,
                wormhole::PCIE_CORES_NOC0,
                wormhole::ROUTER_CORES_NOC0,
                wormhole::SECURITY_CORES_NOC0,
                wormhole::L2CPU_CORES_NOC0,
                {},
                wormhole::NOC0_X_TO_NOC1_X,
                wormhole::NOC0_Y_TO_NOC1_Y);
        case tt::ARCH::QUASAR: {
            // TODO (#2494): Replace grendel::DISPATCH_CORES_NOC0 ({}) with real Quasar dispatch locations
            // once finalized, and revisit translated-coordinate tables in QuasarCoordinateManager.
            return create_coordinate_manager(
                arch,
                noc_translation_enabled,
                harvesting_masks,
                grendel::TENSIX_GRID_SIZE,
                grendel::TENSIX_CORES_NOC0,
                grendel::DRAM_GRID_SIZE,
                flatten_vector(grendel::DRAM_CORES_NOC0),
                grendel::ETH_CORES_NOC0,
                grendel::ARC_GRID_SIZE,
                grendel::ARC_CORES_NOC0,
                grendel::PCIE_GRID_SIZE,
                grendel::PCIE_CORES_NOC0,
                grendel::ROUTER_CORES_NOC0,
                grendel::SECURITY_CORES_NOC0,
                grendel::L2CPU_CORES_NOC0,
                grendel::DISPATCH_CORES_NOC0,
                grendel::NOC0_X_TO_NOC1_X,
                grendel::NOC0_Y_TO_NOC1_Y);
        }
        case tt::ARCH::BLACKHOLE: {
            return create_coordinate_manager(
                arch,
                noc_translation_enabled,
                harvesting_masks,
                blackhole::TENSIX_GRID_SIZE,
                blackhole::TENSIX_CORES_NOC0,
                blackhole::DRAM_GRID_SIZE,
                flatten_vector(blackhole::DRAM_CORES_NOC0),
                blackhole::ETH_CORES_NOC0,
                blackhole::ARC_GRID_SIZE,
                blackhole::ARC_CORES_NOC0,
                blackhole::PCIE_GRID_SIZE,
                blackhole::PCIE_CORES_NOC0,
                blackhole::ROUTER_CORES_NOC0,
                blackhole::SECURITY_CORES_NOC0,
                blackhole::L2CPU_CORES_NOC0,
                {},
                blackhole::NOC0_X_TO_NOC1_X,
                blackhole::NOC0_Y_TO_NOC1_Y);
        }
        default:
            UMD_THROW(
                error::RuntimeError, fmt::format("Unexpected architecture: {} ({})", arch_to_str(arch), (int)arch));
    }
}

std::shared_ptr<CoordinateManager> CoordinateManager::create_coordinate_manager(
    tt::ARCH arch,
    const bool noc_translation_enabled,
    const HarvestingMasks harvesting_masks,
    const tt_xy_pair& tensix_grid_size,
    const std::vector<tt_xy_pair>& tensix_cores,
    const tt_xy_pair& dram_grid_size,
    const std::vector<tt_xy_pair>& dram_cores,
    const std::vector<tt_xy_pair>& eth_cores,
    const tt_xy_pair& arc_grid_size,
    const std::vector<tt_xy_pair>& arc_cores,
    const tt_xy_pair& pcie_grid_size,
    const std::vector<tt_xy_pair>& pcie_cores,
    const std::vector<tt_xy_pair>& router_cores,
    const std::vector<tt_xy_pair>& security_cores,
    const std::vector<tt_xy_pair>& l2cpu_cores,
    const std::vector<tt_xy_pair>& dispatch_cores,
    const std::vector<uint32_t>& noc0_x_to_noc1_x,
    const std::vector<uint32_t>& noc0_y_to_noc1_y,
    const std::vector<tt_xy_pair>& smc_cores) {
    switch (arch) {
        case tt::ARCH::WORMHOLE_B0:
            return std::make_shared<WormholeCoordinateManager>(
                noc_translation_enabled,
                harvesting_masks,
                tensix_grid_size,
                tensix_cores,
                dram_grid_size,
                dram_cores,
                eth_cores,
                arc_grid_size,
                arc_cores,
                pcie_grid_size,
                pcie_cores,
                router_cores,
                security_cores,
                l2cpu_cores,
                dispatch_cores,
                noc0_x_to_noc1_x,
                noc0_y_to_noc1_y,
                smc_cores);
        case tt::ARCH::GRENDEL:
        case tt::ARCH::QUASAR:
            // TODO (#2494): QuasarCoordinateManager currently maps NOC0 -> TRANSLATED as identity.
            // Replace with real Quasar NOC translation tables once the hardware spec is finalized.
            return std::make_shared<QuasarCoordinateManager>(
                noc_translation_enabled,
                harvesting_masks,
                tensix_grid_size,
                tensix_cores,
                dram_grid_size,
                dram_cores,
                eth_cores,
                arc_grid_size,
                arc_cores,
                pcie_grid_size,
                pcie_cores,
                router_cores,
                security_cores,
                l2cpu_cores,
                dispatch_cores,
                noc0_x_to_noc1_x,
                noc0_y_to_noc1_y,
                smc_cores);
        case tt::ARCH::BLACKHOLE:
            return std::make_shared<BlackholeCoordinateManager>(
                noc_translation_enabled,
                harvesting_masks,
                tensix_grid_size,
                tensix_cores,
                dram_grid_size,
                dram_cores,
                eth_cores,
                arc_grid_size,
                arc_cores,
                pcie_grid_size,
                pcie_cores,
                router_cores,
                security_cores,
                l2cpu_cores,
                dispatch_cores,
                noc0_x_to_noc1_x,
                noc0_y_to_noc1_y,
                smc_cores);
        default:
            UMD_THROW(
                error::RuntimeError, fmt::format("Unexpected architecture: {} ({})", arch_to_str(arch), (int)arch));
    }
}

}  // namespace tt::umd
