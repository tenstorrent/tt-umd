// SPDX-FileCopyrightText: © 2024 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "tt-umd/arch/blackhole_implementation.hpp"
#include "tt-umd/coordinates/coordinate_manager.hpp"
#include "tt-umd/types/xy_pair.hpp"

namespace tt {
struct HarvestingMasks;
}  // namespace tt

namespace tt::umd {

class BlackholeCoordinateManager : public CoordinateManager {
public:
    BlackholeCoordinateManager(
        const bool noc_translation_enabled,
        HarvestingMasks harvesting_masks,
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
        const std::vector<uint32_t>& noc0_x_to_noc1_x = {},
        const std::vector<uint32_t>& noc0_y_to_noc1_y = {},
        const tt_xy_pair& l3_grid_size = {0, 0},
        const std::vector<tt_xy_pair>& l3_cores = {});

protected:
    void assert_coordinate_manager_constructor() override;

    void translate_tensix_coords() override;
    void translate_dram_coords() override;
    void translate_eth_coords() override;
    void translate_pcie_coords() override;
    void translate_l2cpu_coords() override;

    void fill_tensix_noc0_translated_mapping() override;
    void fill_dram_noc0_translated_mapping() override;
    void fill_eth_noc0_translated_mapping() override;
    void fill_pcie_noc0_translated_mapping() override;
    void fill_arc_noc0_translated_mapping() override;

    std::vector<CoreCoord> get_tensix_cores() const override;
    std::vector<CoreCoord> get_harvested_tensix_cores() const override;
    std::vector<CoreCoord> get_dram_cores() const override;
    std::vector<CoreCoord> get_harvested_dram_cores() const override;
    std::vector<CoreCoord> get_eth_cores() const override;
    std::vector<CoreCoord> get_harvested_eth_cores() const override;
    std::vector<CoreCoord> get_pcie_cores() const override;
    std::vector<CoreCoord> get_harvested_pcie_cores() const override;
    std::vector<CoreCoord> get_l2cpu_cores() const override;
    std::vector<CoreCoord> get_harvested_l2cpu_cores() const override;
    tt_xy_pair get_tensix_grid_size() const override;
    tt_xy_pair get_dram_grid_size() const override;
    tt_xy_pair get_harvested_tensix_grid_size() const override;
    tt_xy_pair get_harvested_dram_grid_size() const override;

private:
    void map_dram_banks(
        const size_t start_bank,
        const size_t end_bank,
        const size_t x_coord,
        const size_t y_coord_start = blackhole::dram_translated_coordinate_start_y);
};

}  // namespace tt::umd
