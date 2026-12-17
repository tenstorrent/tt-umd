// SPDX-FileCopyrightText: (c) 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <cstddef>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "coordinates/att/grendel_packages.hpp"
#include "tests/test_utils/fetch_local_files.hpp"
#include "tt-umd/arch/blackhole_implementation.hpp"
#include "tt-umd/arch/grendel_implementation.hpp"
#include "tt-umd/arch/wormhole_implementation.hpp"
#include "tt-umd/package_layout.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt-umd/utils/error.hpp"

using namespace tt;
using namespace tt::umd;

// Test SocArchDescriptor creation from arch enum for Wormhole.
TEST(SocArchDescriptor, WormholeFromArch) {
    auto desc = SocArchDescriptor(tt::ARCH::WORMHOLE_B0);

    EXPECT_EQ(desc.get_arch(), tt::ARCH::WORMHOLE_B0);
    EXPECT_EQ(desc.get_grid_size(), wormhole::GRID_SIZE);
    EXPECT_EQ(desc.get_tensix_cores().size(), wormhole::TENSIX_CORES_NOC0.size());
    EXPECT_EQ(desc.get_tensix_cores(), wormhole::TENSIX_CORES_NOC0);
    EXPECT_EQ(desc.get_dram_cores().size(), wormhole::DRAM_CORES_NOC0.size());
    EXPECT_EQ(desc.get_eth_cores().size(), wormhole::ETH_CORES_NOC0.size());
    EXPECT_EQ(desc.get_eth_cores(), wormhole::ETH_CORES_NOC0);
    EXPECT_EQ(desc.get_firmware_cores().size(), wormhole::ARC_CORES_NOC0.size());
    EXPECT_EQ(desc.get_firmware_cores(), wormhole::ARC_CORES_NOC0);
    EXPECT_EQ(desc.get_pcie_cores().size(), wormhole::PCIE_CORES_NOC0.size());
    EXPECT_EQ(desc.get_pcie_cores(), wormhole::PCIE_CORES_NOC0);
    EXPECT_EQ(desc.get_router_cores().size(), wormhole::ROUTER_CORES_NOC0.size());
    EXPECT_EQ(desc.get_worker_l1_size(), wormhole::TENSIX_L1_SIZE);
    EXPECT_EQ(desc.get_eth_l1_size(), wormhole::ETH_L1_SIZE);
    EXPECT_EQ(desc.get_dram_bank_size(), wormhole::DRAM_BANK_SIZE);
    EXPECT_EQ(desc.get_noc0_x_to_noc1_x(), wormhole::NOC0_X_TO_NOC1_X);
    EXPECT_EQ(desc.get_noc0_y_to_noc1_y(), wormhole::NOC0_Y_TO_NOC1_Y);
    EXPECT_TRUE(desc.get_device_descriptor_file_path().empty());
}

// Test SocArchDescriptor creation from arch enum for Blackhole.
TEST(SocArchDescriptor, BlackholeFromArch) {
    auto desc = SocArchDescriptor(tt::ARCH::BLACKHOLE);

    EXPECT_EQ(desc.get_arch(), tt::ARCH::BLACKHOLE);
    EXPECT_EQ(desc.get_grid_size(), blackhole::GRID_SIZE);
    EXPECT_EQ(desc.get_tensix_cores().size(), blackhole::TENSIX_CORES_NOC0.size());
    EXPECT_EQ(desc.get_tensix_cores(), blackhole::TENSIX_CORES_NOC0);
    EXPECT_EQ(desc.get_dram_cores().size(), blackhole::DRAM_CORES_NOC0.size());
    EXPECT_EQ(desc.get_eth_cores().size(), blackhole::ETH_CORES_NOC0.size());
    EXPECT_EQ(desc.get_eth_cores(), blackhole::ETH_CORES_NOC0);
    EXPECT_EQ(desc.get_firmware_cores().size(), blackhole::ARC_CORES_NOC0.size());
    EXPECT_EQ(desc.get_pcie_cores().size(), blackhole::PCIE_CORES_NOC0.size());
    EXPECT_EQ(desc.get_worker_l1_size(), blackhole::TENSIX_L1_SIZE);
    EXPECT_EQ(desc.get_eth_l1_size(), blackhole::ETH_L1_SIZE);
    EXPECT_EQ(desc.get_dram_bank_size(), blackhole::DRAM_BANK_SIZE);
    EXPECT_EQ(desc.get_noc0_x_to_noc1_x(), blackhole::NOC0_X_TO_NOC1_X);
    EXPECT_EQ(desc.get_noc0_y_to_noc1_y(), blackhole::NOC0_Y_TO_NOC1_Y);
}

// Test SocArchDescriptor creation from arch enum for Quasar.
TEST(SocArchDescriptor, QuasarFromArch) {
    auto desc = SocArchDescriptor(tt::ARCH::QUASAR);

    EXPECT_EQ(desc.get_arch(), tt::ARCH::QUASAR);
    EXPECT_EQ(desc.get_grid_size(), grendel::GRID_SIZE);
    EXPECT_EQ(desc.get_tensix_cores().size(), grendel::TENSIX_CORES_NOC0.size());
    EXPECT_EQ(desc.get_dram_cores().size(), grendel::DRAM_CORES_NOC0.size());
    EXPECT_EQ(desc.get_eth_cores().size(), grendel::ETH_CORES_NOC0.size());
    EXPECT_EQ(desc.get_worker_l1_size(), grendel::TENSIX_L1_SIZE);
    EXPECT_EQ(desc.get_eth_l1_size(), grendel::ETH_L1_SIZE);
    EXPECT_EQ(desc.get_dram_bank_size(), grendel::DRAM_BANK_SIZE);
}

// Test SocArchDescriptor creation from YAML for Wormhole.
TEST(SocArchDescriptor, WormholeFromYaml) {
    auto desc = SocArchDescriptor(test_utils::get_soc_desc_path("wormhole_b0_8x10.yaml"));

    EXPECT_EQ(desc.get_arch(), tt::ARCH::WORMHOLE_B0);
    EXPECT_EQ(desc.get_grid_size(), wormhole::GRID_SIZE);
    EXPECT_EQ(desc.get_tensix_cores().size(), wormhole::TENSIX_CORES_NOC0.size());
    EXPECT_EQ(desc.get_dram_cores().size(), wormhole::DRAM_CORES_NOC0.size());
    EXPECT_EQ(desc.get_eth_cores().size(), wormhole::ETH_CORES_NOC0.size());
    EXPECT_EQ(desc.get_firmware_cores().size(), wormhole::ARC_CORES_NOC0.size());
    EXPECT_EQ(desc.get_pcie_cores().size(), wormhole::PCIE_CORES_NOC0.size());
    EXPECT_FALSE(desc.get_device_descriptor_file_path().empty());
}

// Test SocArchDescriptor creation from YAML for Blackhole.
TEST(SocArchDescriptor, BlackholeFromYaml) {
    auto desc = SocArchDescriptor(test_utils::get_soc_desc_path("blackhole_140_arch_no_eth.yaml"));

    EXPECT_EQ(desc.get_arch(), tt::ARCH::BLACKHOLE);
    EXPECT_EQ(desc.get_grid_size(), blackhole::GRID_SIZE);
    EXPECT_EQ(desc.get_tensix_cores().size(), blackhole::TENSIX_CORES_NOC0.size());
    EXPECT_EQ(desc.get_dram_cores().size(), blackhole::DRAM_CORES_NOC0.size());
}

// Test that arch enum and YAML produce consistent results for Wormhole.
TEST(SocArchDescriptor, WormholeArchAndYamlConsistency) {
    auto from_arch = SocArchDescriptor(tt::ARCH::WORMHOLE_B0);
    auto from_yaml = SocArchDescriptor(test_utils::get_soc_desc_path("wormhole_b0_8x10.yaml"));

    EXPECT_EQ(from_arch.get_arch(), from_yaml.get_arch());
    EXPECT_EQ(from_arch.get_grid_size(), from_yaml.get_grid_size());
    EXPECT_EQ(from_arch.get_tensix_cores(), from_yaml.get_tensix_cores());
    EXPECT_EQ(from_arch.get_eth_cores(), from_yaml.get_eth_cores());
    EXPECT_EQ(from_arch.get_firmware_cores(), from_yaml.get_firmware_cores());
    EXPECT_EQ(from_arch.get_pcie_cores(), from_yaml.get_pcie_cores());
    EXPECT_EQ(from_arch.get_router_cores(), from_yaml.get_router_cores());
    EXPECT_EQ(from_arch.get_worker_l1_size(), from_yaml.get_worker_l1_size());
    EXPECT_EQ(from_arch.get_eth_l1_size(), from_yaml.get_eth_l1_size());
    EXPECT_EQ(from_arch.get_dram_bank_size(), from_yaml.get_dram_bank_size());

    // DRAM cores: compare per-channel.
    ASSERT_EQ(from_arch.get_dram_cores().size(), from_yaml.get_dram_cores().size());
    for (size_t i = 0; i < from_arch.get_dram_cores().size(); i++) {
        EXPECT_EQ(from_arch.get_dram_cores()[i], from_yaml.get_dram_cores()[i]);
    }
}

// Test that arch enum and YAML produce consistent results for Blackhole.
TEST(SocArchDescriptor, BlackholeArchAndYamlConsistency) {
    auto from_arch = SocArchDescriptor(tt::ARCH::BLACKHOLE);
    auto from_yaml = SocArchDescriptor(test_utils::get_soc_desc_path("blackhole_140_arch_no_eth.yaml"));

    EXPECT_EQ(from_arch.get_arch(), from_yaml.get_arch());
    EXPECT_EQ(from_arch.get_grid_size(), from_yaml.get_grid_size());
    EXPECT_EQ(from_arch.get_tensix_cores(), from_yaml.get_tensix_cores());
    EXPECT_EQ(from_arch.get_firmware_cores(), from_yaml.get_firmware_cores());
    EXPECT_EQ(from_arch.get_pcie_cores(), from_yaml.get_pcie_cores());
    EXPECT_EQ(from_arch.get_worker_l1_size(), from_yaml.get_worker_l1_size());
    EXPECT_EQ(from_arch.get_eth_l1_size(), from_yaml.get_eth_l1_size());
    EXPECT_EQ(from_arch.get_dram_bank_size(), from_yaml.get_dram_bank_size());

    ASSERT_EQ(from_arch.get_dram_cores().size(), from_yaml.get_dram_cores().size());
    for (size_t i = 0; i < from_arch.get_dram_cores().size(); i++) {
        EXPECT_EQ(from_arch.get_dram_cores()[i], from_yaml.get_dram_cores()[i]);
    }
}

// Test derived data: cores map is populated correctly.
TEST(SocArchDescriptor, WormholeDerivedCoresMap) {
    auto desc = SocArchDescriptor(tt::ARCH::WORMHOLE_B0);

    // Total cores in the map should equal sum of all core type vectors.
    size_t expected_total = desc.get_tensix_cores().size() + desc.get_eth_cores().size() +
                            desc.get_firmware_cores().size() + desc.get_pcie_cores().size() +
                            desc.get_router_cores().size() + desc.get_security_cores().size() +
                            desc.get_l2cpu_cores().size();
    for (const auto& channel : desc.get_dram_cores()) {
        expected_total += channel.size();
    }
    EXPECT_EQ(desc.get_cores().size(), expected_total);

    // Verify tensix cores are in the map with correct type.
    for (const auto& core : desc.get_tensix_cores()) {
        auto it = desc.get_cores().find(core);
        ASSERT_NE(it, desc.get_cores().end());
        EXPECT_EQ(it->second.type, CoreType::WORKER);
        EXPECT_EQ(it->second.l1_size, desc.get_worker_l1_size());
    }

    // Verify ETH cores are in the map with correct type.
    for (const auto& core : desc.get_eth_cores()) {
        auto it = desc.get_cores().find(core);
        ASSERT_NE(it, desc.get_cores().end());
        EXPECT_EQ(it->second.type, CoreType::ETH);
        EXPECT_EQ(it->second.l1_size, desc.get_eth_l1_size());
    }

    // Verify ARC cores.
    for (const auto& core : desc.get_firmware_cores()) {
        auto it = desc.get_cores().find(core);
        ASSERT_NE(it, desc.get_cores().end());
        EXPECT_EQ(it->second.type, CoreType::ARC);
    }

    // Verify PCIE cores.
    for (const auto& core : desc.get_pcie_cores()) {
        auto it = desc.get_cores().find(core);
        ASSERT_NE(it, desc.get_cores().end());
        EXPECT_EQ(it->second.type, CoreType::PCIE);
    }
}

// Test derived data: DRAM channel map.
TEST(SocArchDescriptor, WormholeDRAMChannelMap) {
    auto desc = SocArchDescriptor(tt::ARCH::WORMHOLE_B0);

    EXPECT_EQ(desc.get_dram_cores().size(), wormhole::NUM_DRAM_BANKS);
    for (size_t channel = 0; channel < desc.get_dram_cores().size(); channel++) {
        for (size_t subchannel = 0; subchannel < desc.get_dram_cores()[channel].size(); subchannel++) {
            const tt_xy_pair& core = desc.get_dram_cores()[channel][subchannel];
            auto it = desc.get_dram_core_channel_map().find(core);
            ASSERT_NE(it, desc.get_dram_core_channel_map().end());
            EXPECT_EQ(std::get<0>(it->second), static_cast<int>(channel));
            EXPECT_EQ(std::get<1>(it->second), static_cast<int>(subchannel));
        }
    }
}

// Test derived data: ETH channel map.
TEST(SocArchDescriptor, WormholeETHChannelMap) {
    auto desc = SocArchDescriptor(tt::ARCH::WORMHOLE_B0);

    EXPECT_EQ(desc.get_eth_cores().size(), wormhole::ETH_CORES_NOC0.size());
    for (size_t channel = 0; channel < desc.get_eth_cores().size(); channel++) {
        auto it = desc.get_ethernet_core_channel_map().find(desc.get_eth_cores()[channel]);
        ASSERT_NE(it, desc.get_ethernet_core_channel_map().end());
        EXPECT_EQ(it->second, static_cast<int>(channel));
    }
}

// Test derived data: worker grid size.
TEST(SocArchDescriptor, WormholeWorkerGridSize) {
    auto desc = SocArchDescriptor(tt::ARCH::WORMHOLE_B0);
    EXPECT_EQ(desc.get_worker_grid_size(), wormhole::TENSIX_GRID_SIZE);
}

TEST(SocArchDescriptor, BlackholeWorkerGridSize) {
    auto desc = SocArchDescriptor(tt::ARCH::BLACKHOLE);
    EXPECT_EQ(desc.get_worker_grid_size(), blackhole::TENSIX_GRID_SIZE);
}

// Test static helpers.
TEST(SocArchDescriptor, GetArchFromPath) {
    EXPECT_EQ(
        SocArchDescriptor::get_arch_from_path(test_utils::get_soc_desc_path("wormhole_b0_8x10.yaml")),
        tt::ARCH::WORMHOLE_B0);
    EXPECT_EQ(
        SocArchDescriptor::get_arch_from_path(test_utils::get_soc_desc_path("blackhole_140_arch_no_eth.yaml")),
        tt::ARCH::BLACKHOLE);
}

TEST(SocArchDescriptor, GetGridSizeFromPath) {
    EXPECT_EQ(
        SocArchDescriptor::get_grid_size_from_path(test_utils::get_soc_desc_path("wormhole_b0_8x10.yaml")),
        wormhole::GRID_SIZE);
    EXPECT_EQ(
        SocArchDescriptor::get_grid_size_from_path(test_utils::get_soc_desc_path("blackhole_140_arch_no_eth.yaml")),
        blackhole::GRID_SIZE);
}

// Test invalid arch throws.
TEST(SocArchDescriptor, InvalidArchThrows) {
    EXPECT_THROW(SocArchDescriptor{tt::ARCH::Invalid}, error::UmdException<error::RuntimeError>);
}

// Test invalid YAML path throws.
TEST(SocArchDescriptor, InvalidPathThrows) {
    EXPECT_THROW(SocArchDescriptor("/nonexistent/path.yaml"), error::UmdException<error::RuntimeError>);
}

// Test calculate_grid_size utility.
TEST(SocArchDescriptor, CalculateGridSize) {
    std::vector<tt_xy_pair> cores = {{1, 2}, {1, 3}, {2, 2}, {2, 3}, {3, 2}, {3, 3}};
    tt_xy_pair grid = SocArchDescriptor::calculate_grid_size(cores);
    EXPECT_EQ(grid.x, 3);
    EXPECT_EQ(grid.y, 2);

    std::vector<tt_xy_pair> empty_cores = {};
    tt_xy_pair empty_grid = SocArchDescriptor::calculate_grid_size(empty_cores);
    EXPECT_EQ(empty_grid.x, 0);
    EXPECT_EQ(empty_grid.y, 0);
}

// Test Blackhole derived data.
TEST(SocArchDescriptor, BlackholeDRAMChannelMap) {
    auto desc = SocArchDescriptor(tt::ARCH::BLACKHOLE);

    EXPECT_EQ(desc.get_dram_cores().size(), blackhole::NUM_DRAM_BANKS);
    for (size_t channel = 0; channel < desc.get_dram_cores().size(); channel++) {
        EXPECT_EQ(desc.get_dram_cores()[channel].size(), blackhole::NUM_NOC_PORTS_PER_DRAM_BANK);
        for (size_t subchannel = 0; subchannel < desc.get_dram_cores()[channel].size(); subchannel++) {
            const tt_xy_pair& core = desc.get_dram_cores()[channel][subchannel];
            auto it = desc.get_dram_core_channel_map().find(core);
            ASSERT_NE(it, desc.get_dram_core_channel_map().end());
            EXPECT_EQ(std::get<0>(it->second), static_cast<int>(channel));
            EXPECT_EQ(std::get<1>(it->second), static_cast<int>(subchannel));
        }
    }
}

// Test Wormhole: no security and no L2CPU cores.
TEST(SocArchDescriptor, WormholeNoSecurityNoL2CPU) {
    auto desc = SocArchDescriptor(tt::ARCH::WORMHOLE_B0);
    EXPECT_TRUE(desc.get_security_cores().empty());
    EXPECT_TRUE(desc.get_l2cpu_cores().empty());
}

// Test Blackhole: has security and L2CPU cores.
TEST(SocArchDescriptor, BlackholeHasSecurityAndL2CPU) {
    auto desc = SocArchDescriptor(tt::ARCH::BLACKHOLE);
    EXPECT_FALSE(desc.get_security_cores().empty());
    EXPECT_FALSE(desc.get_l2cpu_cores().empty());
}

// Test Blackhole simulation 1x2 YAML descriptor.
TEST(SocArchDescriptor, BlackholeSimulation1x2) {
    auto desc = SocArchDescriptor(test_utils::get_soc_desc_path("blackhole_simulation_1x2.yaml"));

    EXPECT_EQ(desc.get_arch(), tt::ARCH::BLACKHOLE);
    EXPECT_EQ(desc.get_grid_size(), tt_xy_pair(2, 2));

    // 2 tensix cores: (0,1) and (1,1).
    EXPECT_EQ(desc.get_tensix_cores().size(), 2);
    EXPECT_EQ(desc.get_tensix_cores()[0], tt_xy_pair(0, 1));
    EXPECT_EQ(desc.get_tensix_cores()[1], tt_xy_pair(1, 1));

    // 1 DRAM bank with 1 core: (1,0).
    ASSERT_EQ(desc.get_dram_cores().size(), 1);
    ASSERT_EQ(desc.get_dram_cores()[0].size(), 1);
    EXPECT_EQ(desc.get_dram_cores()[0][0], tt_xy_pair(1, 0));

    // 1 router core: (0,0).
    EXPECT_EQ(desc.get_router_cores().size(), 1);
    EXPECT_EQ(desc.get_router_cores()[0], tt_xy_pair(0, 0));

    // No ARC, PCIe, ETH cores.
    EXPECT_TRUE(desc.get_firmware_cores().empty());
    EXPECT_TRUE(desc.get_pcie_cores().empty());
    EXPECT_TRUE(desc.get_eth_cores().empty());

    // Memory sizes.
    EXPECT_EQ(desc.get_worker_l1_size(), 1572864);
    EXPECT_EQ(desc.get_dram_bank_size(), 1073741824);
    EXPECT_EQ(desc.get_eth_l1_size(), 0);

    // Worker grid size: 2x1.
    EXPECT_EQ(desc.get_worker_grid_size(), tt_xy_pair(2, 1));

    // NOC mappings.
    ASSERT_EQ(desc.get_noc0_x_to_noc1_x().size(), 2);
    EXPECT_EQ(desc.get_noc0_x_to_noc1_x()[0], 1);
    EXPECT_EQ(desc.get_noc0_x_to_noc1_x()[1], 0);
    ASSERT_EQ(desc.get_noc0_y_to_noc1_y().size(), 2);
    EXPECT_EQ(desc.get_noc0_y_to_noc1_y()[0], 1);
    EXPECT_EQ(desc.get_noc0_y_to_noc1_y()[1], 0);
}

// Test Quasar simulation 1x1 YAML descriptor.
TEST(SocArchDescriptor, QuasarSimulation1x1) {
    auto desc = SocArchDescriptor(test_utils::get_soc_desc_path("quasar_simulation_1x1.yaml"));

    EXPECT_EQ(desc.get_arch(), tt::ARCH::QUASAR);
    EXPECT_EQ(desc.get_grid_size(), tt_xy_pair(1, 3));

    // 1 tensix core: (0,1).
    ASSERT_EQ(desc.get_tensix_cores().size(), 1);
    EXPECT_EQ(desc.get_tensix_cores()[0], tt_xy_pair(0, 1));

    // 1 DRAM bank with 1 core: (0,0).
    ASSERT_EQ(desc.get_dram_cores().size(), 1);
    ASSERT_EQ(desc.get_dram_cores()[0].size(), 1);
    EXPECT_EQ(desc.get_dram_cores()[0][0], tt_xy_pair(0, 0));

    // 1 router core: (0,2).
    EXPECT_EQ(desc.get_router_cores().size(), 1);
    EXPECT_EQ(desc.get_router_cores()[0], tt_xy_pair(0, 2));

    // No ARC, PCIe, ETH cores.
    EXPECT_TRUE(desc.get_firmware_cores().empty());
    EXPECT_TRUE(desc.get_pcie_cores().empty());
    EXPECT_TRUE(desc.get_eth_cores().empty());

    // Memory sizes.
    EXPECT_EQ(desc.get_worker_l1_size(), 4194304);
    EXPECT_EQ(desc.get_dram_bank_size(), 1073741824);
    EXPECT_EQ(desc.get_eth_l1_size(), 0);

    // Worker grid size: 1x1.
    EXPECT_EQ(desc.get_worker_grid_size(), tt_xy_pair(1, 1));
}

// Test Wormhole B0 1x1 YAML descriptor.
TEST(SocArchDescriptor, WormholeB01x1) {
    auto desc = SocArchDescriptor(test_utils::get_soc_desc_path("wormhole_b0_1x1.yaml"));

    EXPECT_EQ(desc.get_arch(), tt::ARCH::WORMHOLE_B0);
    EXPECT_EQ(desc.get_grid_size(), tt_xy_pair(10, 12));

    // 1 tensix core: (1,1).
    ASSERT_EQ(desc.get_tensix_cores().size(), 1);
    EXPECT_EQ(desc.get_tensix_cores()[0], tt_xy_pair(1, 1));

    // 6 DRAM banks with 3 ports each.
    ASSERT_EQ(desc.get_dram_cores().size(), 6);
    for (const auto& bank : desc.get_dram_cores()) {
        EXPECT_EQ(bank.size(), 3);
    }

    // 16 ETH cores.
    EXPECT_EQ(desc.get_eth_cores().size(), 16);

    // 1 ARC core: (0,10).
    ASSERT_EQ(desc.get_firmware_cores().size(), 1);
    EXPECT_EQ(desc.get_firmware_cores()[0], tt_xy_pair(0, 10));

    // 1 PCIe core: (0,3).
    ASSERT_EQ(desc.get_pcie_cores().size(), 1);
    EXPECT_EQ(desc.get_pcie_cores()[0], tt_xy_pair(0, 3));

    // Memory sizes match wormhole constants.
    EXPECT_EQ(desc.get_worker_l1_size(), wormhole::TENSIX_L1_SIZE);
    EXPECT_EQ(desc.get_dram_bank_size(), wormhole::DRAM_BANK_SIZE);
    EXPECT_EQ(desc.get_eth_l1_size(), wormhole::ETH_L1_SIZE);

    // Worker grid size: 1x1.
    EXPECT_EQ(desc.get_worker_grid_size(), tt_xy_pair(1, 1));

    // NOC mappings should be the same as full wormhole.
    EXPECT_EQ(desc.get_noc0_x_to_noc1_x(), wormhole::NOC0_X_TO_NOC1_X);
    EXPECT_EQ(desc.get_noc0_y_to_noc1_y(), wormhole::NOC0_Y_TO_NOC1_Y);

    // Many router cores (grid is full 10x12 but only 1 tensix worker).
    EXPECT_FALSE(desc.get_router_cores().empty());
}

// Test all available YAML descriptors can be loaded.
TEST(SocArchDescriptor, AllSocDescriptors) {
    for (const std::string& soc_desc_yaml : test_utils::get_all_soc_descs()) {
        EXPECT_NO_THROW(SocArchDescriptor{soc_desc_yaml}) << "Failed to load: " << soc_desc_yaml;
    }
}

// Writes a copy of quasar_32_arch.yaml with the given ip_variant line appended.
static std::filesystem::path write_quasar_with_ip_variant(const std::string& ip_variant) {
    const std::filesystem::path path = std::filesystem::temp_directory_path() / ("quasar_" + ip_variant + ".yaml");
    std::filesystem::copy_file(
        test_utils::get_soc_desc_path("quasar_32_arch.yaml"), path, std::filesystem::copy_options::overwrite_existing);
    std::ofstream(path, std::ios::app) << "\nip_variant: " << ip_variant << "\n";
    return path;
}

TEST(SocArchDescriptor, IpVariant) {
    EXPECT_FALSE(SocArchDescriptor(test_utils::get_soc_desc_path("quasar_32_arch.yaml")).get_ip_variant().has_value());

    const std::vector<std::pair<std::string, tt::IpVariant>> variants = {
        {"grendel", tt::IpVariant::GRENDEL},
        {"horizon", tt::IpVariant::HORIZON},
        {"saturn", tt::IpVariant::SATURN},
        {"trinity", tt::IpVariant::TRINITY},
    };
    for (const auto& [name, variant] : variants) {
        const std::filesystem::path path = write_quasar_with_ip_variant(name);
        EXPECT_EQ(SocArchDescriptor(path.string()).get_ip_variant(), variant);
        std::filesystem::remove(path);
    }
}

TEST(SocArchDescriptor, UnknownIpVariantThrows) {
    const std::filesystem::path path = write_quasar_with_ip_variant("unknown");
    EXPECT_THROW(SocArchDescriptor(path.string()), error::UmdException<error::RuntimeError>);
    std::filesystem::remove(path);
}

// A QUASAR descriptor with no functional workers and no `features`. `firmware_keys` holds the `arc:` and
// `smc:` lines, or nothing.
static std::filesystem::path write_firmware_key_descriptor(const std::string& name, const std::string& firmware_keys) {
    const std::filesystem::path path = std::filesystem::temp_directory_path() / (name + ".yaml");
    std::ofstream(path) << "grid:\n  x_size: 2\n  y_size: 2\n"
                        << firmware_keys
                        << "pcie: []\n"
                           "dram: [[0-0, 1-0]]\n"
                           "eth: []\n"
                           "functional_workers: []\n"
                           "router_only: []\n"
                           "worker_l1_size: 0\n"
                           "dram_bank_size: 8589934592\n"
                           "eth_l1_size: 0\n"
                           "arch_name: QUASAR\n";
    return path;
}

TEST(SocArchDescriptor, SmcIsAnAliasOfArc) {
    EXPECT_EQ(CoreType::SMC, CoreType::ARC);
    EXPECT_EQ(to_str(CoreType::SMC), "ARC");
    EXPECT_EQ(type_shorthand(CoreType::SMC), 'a');
}

TEST(SocArchDescriptor, SmcKeyGivesTheSameCoresAsArcKey) {
    const std::filesystem::path arc_path = write_firmware_key_descriptor("firmware_key_arc", "arc: [0-1, 1-1]\n");
    const std::filesystem::path smc_path = write_firmware_key_descriptor("firmware_key_smc", "smc: [0-1, 1-1]\n");

    const SocArchDescriptor arc_desc(arc_path.string());
    const SocArchDescriptor smc_desc(smc_path.string());
    const std::vector<tt_xy_pair> expected = {{0, 1}, {1, 1}};
    EXPECT_EQ(arc_desc.get_firmware_cores(), expected);
    EXPECT_EQ(smc_desc.get_firmware_cores(), expected);

    std::filesystem::remove(arc_path);
    std::filesystem::remove(smc_path);
}

TEST(SocArchDescriptor, EmptySmcListMeansNoFirmwareCores) {
    const std::filesystem::path path = write_firmware_key_descriptor("firmware_key_smc_empty", "smc: []\n");
    EXPECT_TRUE(SocArchDescriptor(path.string()).get_firmware_cores().empty());
    std::filesystem::remove(path);
}

// Expects constructing a descriptor from `path` to throw a RuntimeError that names both keys.
static void expect_error_naming_arc_and_smc(const std::filesystem::path& path) {
    try {
        (void)SocArchDescriptor(path.string());
        ADD_FAILURE() << "Expected a RuntimeError for " << path;
    } catch (const error::UmdException<error::RuntimeError>& e) {
        const std::string message = e.what();
        EXPECT_NE(message.find("'arc'"), std::string::npos) << message;
        EXPECT_NE(message.find("'smc'"), std::string::npos) << message;
    }
}

TEST(SocArchDescriptor, ArcAndSmcKeysTogetherThrow) {
    const std::filesystem::path both = write_firmware_key_descriptor("firmware_key_both", "arc: [0-1]\nsmc: [1-1]\n");
    expect_error_naming_arc_and_smc(both);
    std::filesystem::remove(both);

    const std::filesystem::path one_empty =
        write_firmware_key_descriptor("firmware_key_both_one_empty", "arc: []\nsmc: [0-1]\n");
    expect_error_naming_arc_and_smc(one_empty);
    std::filesystem::remove(one_empty);
}

TEST(SocArchDescriptor, NeitherArcNorSmcKeyThrows) {
    const std::filesystem::path path = write_firmware_key_descriptor("firmware_key_none", "");
    expect_error_naming_arc_and_smc(path);
    std::filesystem::remove(path);
}

// Package layouts, derived from the package's chiplet-local table. Handles: DRAM chiplet i CCE c is DRAM core (2i + c,
// 0), DRAM chiplet i's SMC is (i, 1), ethernet chiplet HSIO tile h CCE c is eth core (4 + c, h).

static void expect_dram_chiplet(
    const DramChipletInfo& dram_chiplet, uint32_t instance, uint32_t dram_channel, const std::vector<D2dLink>& links) {
    SCOPED_TRACE("DRAM chiplet " + std::to_string(instance));
    EXPECT_EQ(dram_chiplet.instance, instance);
    EXPECT_EQ(dram_chiplet.dram_channel, dram_channel);
    EXPECT_EQ(dram_chiplet.smc, tt_xy_pair(instance, 1));
    EXPECT_EQ(dram_chiplet.cce[0], tt_xy_pair(2 * instance, 0));
    EXPECT_EQ(dram_chiplet.cce[1], tt_xy_pair(2 * instance + 1, 0));
    ASSERT_EQ(dram_chiplet.links.size(), links.size());
    for (size_t i = 0; i < links.size(); ++i) {
        EXPECT_EQ(dram_chiplet.links[i].d2d, links[i].d2d) << "link " << i;
        EXPECT_EQ(dram_chiplet.links[i].peer, links[i].peer) << "link " << i;
        EXPECT_EQ(dram_chiplet.links[i].peer_instance, links[i].peer_instance) << "link " << i;
        EXPECT_EQ(dram_chiplet.links[i].peer_d2d, links[i].peer_d2d) << "link " << i;
    }
}

static void expect_same_layout(const PackageLayout& actual, const PackageLayout& expected) {
    ASSERT_EQ(actual.dram_chiplets.size(), expected.dram_chiplets.size());
    for (size_t m = 0; m < expected.dram_chiplets.size(); ++m) {
        const DramChipletInfo& a = actual.dram_chiplets[m];
        const DramChipletInfo& e = expected.dram_chiplets[m];
        EXPECT_EQ(a.instance, e.instance);
        EXPECT_EQ(a.dram_channel, e.dram_channel);
        EXPECT_EQ(a.smc, e.smc);
        EXPECT_EQ(a.cce, e.cce);
        ASSERT_EQ(a.links.size(), e.links.size());
        for (size_t i = 0; i < e.links.size(); ++i) {
            EXPECT_EQ(a.links[i].d2d, e.links[i].d2d);
            EXPECT_EQ(a.links[i].peer, e.links[i].peer);
            EXPECT_EQ(a.links[i].peer_instance, e.links[i].peer_instance);
            EXPECT_EQ(a.links[i].peer_d2d, e.links[i].peer_d2d);
        }
    }
    ASSERT_EQ(actual.ethernet_chiplet.has_value(), expected.ethernet_chiplet.has_value());
    if (expected.ethernet_chiplet.has_value()) {
        ASSERT_EQ(actual.ethernet_chiplet->cces.size(), expected.ethernet_chiplet->cces.size());
        for (size_t i = 0; i < expected.ethernet_chiplet->cces.size(); ++i) {
            EXPECT_EQ(actual.ethernet_chiplet->cces[i].core, expected.ethernet_chiplet->cces[i].core);
            EXPECT_EQ(actual.ethernet_chiplet->cces[i].hsio, expected.ethernet_chiplet->cces[i].hsio);
            EXPECT_EQ(actual.ethernet_chiplet->cces[i].cce, expected.ethernet_chiplet->cces[i].cce);
        }
    }
}

// A QUASAR package-shaped descriptor on a 6 x 4 grid. `package` is the whole `package:` line, or empty.
static std::filesystem::path write_package_descriptor(
    const std::string& name,
    const std::string& package,
    const std::string& dram,
    const std::string& eth,
    const std::string& smc) {
    const std::filesystem::path path = std::filesystem::temp_directory_path() / (name + ".yaml");
    std::ofstream(path) << package << "grid:\n  x_size: 6\n  y_size: 4\n"
                        << "smc: [" << smc << "]\n"
                        << "pcie: []\n"
                        << "dram: [" << dram << "]\n"
                        << "eth: [" << eth << "]\n"
                        << "functional_workers: []\n"
                           "router_only: []\n"
                           "worker_l1_size: 0\n"
                           "dram_bank_size: 8589934592\n"
                           "eth_l1_size: 4194304\n"
                           "arch_name: QUASAR\n";
    return path;
}

// Expects constructing a descriptor from `path` to throw a RuntimeError whose message holds every part.
static void expect_descriptor_error(const std::filesystem::path& path, const std::vector<std::string>& parts) {
    SCOPED_TRACE(path.string());
    try {
        (void)SocArchDescriptor(path.string());
        ADD_FAILURE() << "Expected a RuntimeError";
    } catch (const error::UmdException<error::RuntimeError>& e) {
        const std::string message = e.what();
        for (const std::string& part : parts) {
            EXPECT_NE(message.find(part), std::string::npos) << "'" << part << "' not in: " << message;
        }
    }
    std::filesystem::remove(path);
}

static void expect_layout_error(
    const SocArchDescriptor& descriptor, const att::PackageMaps& package, const std::vector<std::string>& parts) {
    try {
        (void)derive_package_layout(descriptor, package);
        ADD_FAILURE() << "Expected a RuntimeError";
    } catch (const error::UmdException<error::RuntimeError>& e) {
        const std::string message = e.what();
        for (const std::string& part : parts) {
            EXPECT_NE(message.find(part), std::string::npos) << "'" << part << "' not in: " << message;
        }
    }
}

TEST(SocArchDescriptor, DramChiplet1x1RecordsOneChiplet) {
    const SocArchDescriptor desc(test_utils::get_soc_desc_path("mimir_1x1.yaml"));
    EXPECT_EQ(desc.get_package_name(), std::optional<std::string>("mimir_1x1"));
    const PackageLayout& layout = desc.get_package_layout();
    EXPECT_FALSE(layout.empty());
    ASSERT_EQ(layout.dram_chiplets.size(), 1u);
    expect_dram_chiplet(layout.dram_chiplets[0], 0, 0, {});
    EXPECT_FALSE(layout.ethernet_chiplet.has_value());

    EXPECT_EQ(layout.dram_chiplet_cce_at({0, 0}), std::make_optional(std::make_pair(0u, 0u)));
    EXPECT_EQ(layout.dram_chiplet_cce_at({1, 0}), std::make_optional(std::make_pair(0u, 1u)));
    EXPECT_FALSE(layout.dram_chiplet_cce_at({0, 1}).has_value());
    EXPECT_EQ(layout.ethernet_chiplet_cce_at({4, 0}), nullptr);
}

TEST(SocArchDescriptor, DramChiplet2xRecordsPackageRoutes) {
    const SocArchDescriptor desc(test_utils::get_soc_desc_path("mimir_2x_package.yaml"));
    EXPECT_EQ(desc.get_package_name(), std::optional<std::string>("mimir_2x"));
    const PackageLayout& layout = desc.get_package_layout();
    ASSERT_EQ(layout.dram_chiplets.size(), 2u);
    expect_dram_chiplet(layout.dram_chiplets[0], 0, 0, {{1, ChipletKind::DRAM, 1, 0}});
    expect_dram_chiplet(layout.dram_chiplets[1], 1, 1, {{0, ChipletKind::DRAM, 0, 1}});
    EXPECT_FALSE(layout.ethernet_chiplet.has_value());
    EXPECT_EQ(layout.dram_chiplet_cce_at({3, 0}), std::make_optional(std::make_pair(1u, 1u)));
}

TEST(SocArchDescriptor, PackageRecordsEtherChipletHsioTile) {
    const SocArchDescriptor desc(test_utils::get_soc_desc_path("mmk.yaml"));
    EXPECT_EQ(desc.get_package_name(), std::optional<std::string>("mmk"));
    EXPECT_EQ(desc.get_eth_l1_size(), 0x400000u);
    const PackageLayout& layout = desc.get_package_layout();
    ASSERT_EQ(layout.dram_chiplets.size(), 2u);
    expect_dram_chiplet(layout.dram_chiplets[0], 0, 0, {{1, ChipletKind::DRAM, 1, 0}});
    expect_dram_chiplet(
        layout.dram_chiplets[1], 1, 1, {{0, ChipletKind::DRAM, 0, 1}, {1, ChipletKind::ETHERNET, 0, 2}});

    ASSERT_TRUE(layout.ethernet_chiplet.has_value());
    const std::vector<EthernetChipletCce>& cces = layout.ethernet_chiplet->cces;
    ASSERT_EQ(cces.size(), desc.get_eth_cores().size());
    ASSERT_EQ(cces.size(), 8u);
    for (size_t i = 0; i < cces.size(); ++i) {
        EXPECT_EQ(cces[i].core, desc.get_eth_cores()[i]);
        // Eth core (4 + c, h) is CCE c of HSIO tile h.
        EXPECT_EQ(cces[i].hsio, cces[i].core.y) << i;
        EXPECT_EQ(cces[i].cce, cces[i].core.x - 4) << i;
    }
    const EthernetChipletCce* cce = layout.ethernet_chiplet_cce_at({5, 2});
    ASSERT_NE(cce, nullptr);
    EXPECT_EQ(cce->hsio, 2u);
    EXPECT_EQ(cce->cce, 1u);
    EXPECT_EQ(layout.ethernet_chiplet_cce_at({0, 0}), nullptr);
    EXPECT_FALSE(layout.dram_chiplet_cce_at({4, 0}).has_value());
}

TEST(SocArchDescriptor, EtherChipletCoresFollowTheEthList) {
    const std::filesystem::path path = write_package_descriptor(
        "package_eth_order", "package: mmk\n", "[0-0, 1-0], [2-0, 3-0]", "5-3, 4-1", "0-1, 1-1");
    const SocArchDescriptor desc(path.string());
    std::filesystem::remove(path);
    const PackageLayout& layout = desc.get_package_layout();
    ASSERT_TRUE(layout.ethernet_chiplet.has_value());
    const std::vector<EthernetChipletCce>& cces = layout.ethernet_chiplet->cces;
    ASSERT_EQ(cces.size(), 2u);
    EXPECT_EQ(cces[0].core, tt_xy_pair(5, 3));
    EXPECT_EQ(cces[0].hsio, 3u);
    EXPECT_EQ(cces[0].cce, 1u);
    EXPECT_EQ(cces[1].core, tt_xy_pair(4, 1));
    EXPECT_EQ(cces[1].hsio, 1u);
    EXPECT_EQ(cces[1].cce, 0u);
}

TEST(SocArchDescriptor, EtherChipletRejectsAPartialMap) {
    // (3, 1) has no ETH_CCE_CTRL row in the chiplet-local table.
    expect_descriptor_error(
        write_package_descriptor(
            "package_eth_no_row", "package: mmk\n", "[0-0, 1-0], [2-0, 3-0]", "4-0, 3-1", "0-1, 1-1"),
        {"mmk", "eth core (3, 1) has no ETH_CCE_CTRL row"});
}

TEST(SocArchDescriptor, EtherChipletRejectsADramChipletId) {
    // Eth cores on a package with no ethernet chiplet bus.
    expect_descriptor_error(
        write_package_descriptor(
            "package_2x_with_eth", "package: mimir_2x\n", "[0-0, 1-0], [2-0, 3-0]", "4-0", "0-1, 1-1"),
        {"mimir_2x", "'eth'", "expected no eth cores", "found 1"});
    expect_descriptor_error(
        write_package_descriptor("package_1x1_with_eth", "package: mimir_1x1\n", "[0-0, 1-0]", "4-0, 5-0", "0-1"),
        {"mimir_1x1", "'eth'", "expected no eth cores", "found 2"});
}

TEST(SocArchDescriptor, PackageRejectsAnUnknownName) {
    expect_descriptor_error(
        write_package_descriptor("package_unknown", "package: mimir_4x\n", "[0-0, 1-0]", "", "0-1"),
        {"mimir_4x", "mimir_1x1", "mimir_2x", "mmk"});
}

TEST(SocArchDescriptor, PackageRejectsAChannelThatIsNotOneDramChiplet) {
    // CCE1 before CCE0.
    expect_descriptor_error(
        write_package_descriptor("package_channel_reversed", "package: mimir_1x1\n", "[1-0, 0-0]", "", "0-1"),
        {"mimir_1x1", "dram channel 0 [(1, 0), (0, 0)] is not one DRAM chiplet"});
    // One CCE of each DRAM chiplet in each channel.
    expect_descriptor_error(
        write_package_descriptor(
            "package_channel_split", "package: mimir_2x\n", "[1-0, 2-0], [0-0, 3-0]", "", "0-1, 1-1"),
        {"mimir_2x", "dram channel 0 [(1, 0), (2, 0)] is not one DRAM chiplet"});
    // One entry.
    expect_descriptor_error(
        write_package_descriptor("package_channel_one_entry", "package: mimir_1x1\n", "[0-0]", "", "0-1"),
        {"mimir_1x1", "dram channel 0 [(0, 0)] is not one DRAM chiplet"});
    // An entry with no DRAM_CCE_L1 row.
    expect_descriptor_error(
        write_package_descriptor("package_channel_no_row", "package: mimir_1x1\n", "[0-0, 1-1]", "", "0-1"),
        {"mimir_1x1", "dram channel 0 [(0, 0), (1, 1)] is not one DRAM chiplet"});
}

TEST(SocArchDescriptor, PackageRejectsADramChipletWithoutSmc) {
    expect_descriptor_error(
        write_package_descriptor(
            "package_dram_chiplet_no_smc", "package: mimir_2x\n", "[0-0, 1-0], [2-0, 3-0]", "", "0-1"),
        {"mimir_2x", "DRAM chiplet 1", "found 0"});
}

TEST(SocArchDescriptor, PackageRejectsADramChipletWithTwoSmcs) {
    expect_descriptor_error(
        write_package_descriptor(
            "package_dram_chiplet_two_smcs", "package: mimir_2x\n", "[0-0, 1-0], [2-0, 3-0]", "", "0-1, 0-1, 1-1"),
        {"mimir_2x", "DRAM chiplet 0", "found 2", "(0, 1), (0, 1)"});
}

TEST(SocArchDescriptor, PackageRejectsCoreListsThatDisagreeWithTheName) {
    expect_descriptor_error(
        write_package_descriptor("package_mmk_no_eth", "package: mmk\n", "[0-0, 1-0], [2-0, 3-0]", "", "0-1, 1-1"),
        {"mmk", "'eth'", "expected the ethernet chiplet CCEs", "found 0"});
    expect_descriptor_error(
        write_package_descriptor(
            "package_1x1_two_channels", "package: mimir_1x1\n", "[0-0, 1-0], [2-0, 3-0]", "", "0-1, 1-1"),
        {"mimir_1x1", "'dram'", "expected DRAM chiplet instances [0], found [0, 1]"});
    expect_descriptor_error(
        write_package_descriptor("package_1x1_on_dram_chiplet1", "package: mimir_1x1\n", "[2-0, 3-0]", "", "1-1"),
        {"mimir_1x1", "'dram'", "expected DRAM chiplet instances [0], found [1]"});
    expect_descriptor_error(
        write_package_descriptor("package_2x_one_channel", "package: mimir_2x\n", "[0-0, 1-0]", "", "0-1"),
        {"mimir_2x", "'dram'", "expected DRAM chiplet instances [0, 1], found [0]"});
}

TEST(SocArchDescriptor, PackageRejectsALinkOutsideTheLayout) {
    const SocArchDescriptor desc(test_utils::get_soc_desc_path("mimir_2x_package.yaml"));
    att::PackageMaps package = att::find_package_maps("mimir_2x");

    // An ethernet chiplet peer on a package whose layout has none.
    const att::PackageD2dLink ethernet_chiplet_link[] = {{1, 1, ChipletKind::ETHERNET, 0, 2}};
    package.d2d_links = ethernet_chiplet_link;
    expect_layout_error(desc, package, {"mimir_2x", "DRAM chiplet 1 D2D1 to ethernet chiplet 0 D2D2"});

    // A DRAM chiplet the layout does not contain, on either end.
    const att::PackageD2dLink absent_dram_chiplet_link[] = {{2, 0, ChipletKind::DRAM, 0, 0}};
    package.d2d_links = absent_dram_chiplet_link;
    expect_layout_error(desc, package, {"mimir_2x", "DRAM chiplet 2 D2D0 to DRAM chiplet 0 D2D0", "[0, 1]"});
    const att::PackageD2dLink absent_peer_link[] = {{0, 0, ChipletKind::DRAM, 2, 1}};
    package.d2d_links = absent_peer_link;
    expect_layout_error(desc, package, {"mimir_2x", "DRAM chiplet 0 D2D0 to DRAM chiplet 2 D2D1"});
}

TEST(SocArchDescriptor, PackageRejectsAnEntryWithoutChipletLocalTable) {
    const SocArchDescriptor desc(test_utils::get_soc_desc_path("mimir_1x1.yaml"));
    att::PackageMaps package = att::find_package_maps("mimir_1x1");
    package.chiplet_local = nullptr;
    expect_layout_error(desc, package, {"mimir_1x1", "chiplet-local"});
}

TEST(SocArchDescriptor, PackageWithAnExtraSmcKeepsItsLayout) {
    const std::vector<std::tuple<std::string, std::string, std::string>> packages = {
        {"mimir_2x", "mimir_2x_package.yaml", ""},
        {"mmk", "mmk.yaml", "4-0, 4-1, 4-2, 4-3, 5-0, 5-1, 5-2, 5-3"},
    };
    for (const auto& [name, shipped, eth] : packages) {
        SCOPED_TRACE(name);
        // (2, 1) is bound to no DRAM chiplet and keeps the SMC grid full.
        const std::filesystem::path path = write_package_descriptor(
            "package_extra_smc_" + name, "package: " + name + "\n", "[0-0, 1-0], [2-0, 3-0]", eth, "0-1, 1-1, 2-1");
        const auto desc = std::make_shared<SocArchDescriptor>(path.string());
        std::filesystem::remove(path);
        expect_same_layout(
            desc->get_package_layout(), SocArchDescriptor(test_utils::get_soc_desc_path(shipped)).get_package_layout());

        const SocDescriptor soc_desc(desc, {.noc_translation_enabled = false});
        EXPECT_EQ(soc_desc.get_cores(CoreType::SMC).size(), 3u);
        EXPECT_EQ(soc_desc.get_grid_size(CoreType::SMC), tt_xy_pair(3, 1));
    }
}

TEST(SocArchDescriptor, DescriptorWithoutPackageHasAnEmptyLayout) {
    const SocArchDescriptor quasar(test_utils::get_soc_desc_path("quasar_simulation_1x1.yaml"));
    EXPECT_FALSE(quasar.get_package_name().has_value());
    EXPECT_TRUE(quasar.get_package_layout().empty());

    // Core lists no package would accept are not checked without the key.
    const std::filesystem::path path =
        write_package_descriptor("package_absent", "", "[1-0, 0-0], [2-0]", "3-3", "0-1, 1-1");
    const SocArchDescriptor desc(path.string());
    std::filesystem::remove(path);
    EXPECT_FALSE(desc.get_package_name().has_value());
    EXPECT_TRUE(desc.get_package_layout().empty());
    EXPECT_TRUE(desc.get_package_layout().dram_chiplets.empty());
    EXPECT_FALSE(desc.get_package_layout().ethernet_chiplet.has_value());

    EXPECT_TRUE(SocArchDescriptor(tt::ARCH::QUASAR).get_package_layout().empty());
}

TEST(SocArchDescriptor, DramChannelOrderNeedNotFollowDramChipletInstances) {
    const std::filesystem::path path = write_package_descriptor(
        "package_channels_swapped", "package: mimir_2x\n", "[2-0, 3-0], [0-0, 1-0]", "", "0-1, 1-1");
    const SocArchDescriptor desc(path.string());
    std::filesystem::remove(path);
    const PackageLayout& layout = desc.get_package_layout();
    ASSERT_EQ(layout.dram_chiplets.size(), 2u);
    expect_dram_chiplet(layout.dram_chiplets[0], 0, 1, {{1, ChipletKind::DRAM, 1, 0}});
    expect_dram_chiplet(layout.dram_chiplets[1], 1, 0, {{0, ChipletKind::DRAM, 0, 1}});
    EXPECT_EQ(layout.dram_chiplet_cce_at({1, 0}), std::make_optional(std::make_pair(0u, 1u)));
}

// The full-grid check of the SMC list belongs to the coordinate manager, so it runs when the SocDescriptor
// is built, after the layout: an SMC list the layout accepts can still fail there.
TEST(SocArchDescriptor, SmcListOutsideAFullGridFailsAtSocDescriptor) {
    // (2, 2) is bound to no DRAM chiplet and leaves (0, 2), (1, 2) and (2, 1) empty.
    const std::filesystem::path path = write_package_descriptor(
        "package_smc_partial_grid", "package: mimir_2x\n", "[0-0, 1-0], [2-0, 3-0]", "", "0-1, 1-1, 2-2");
    const auto desc = std::make_shared<SocArchDescriptor>(path.string());
    std::filesystem::remove(path);
    ASSERT_EQ(desc->get_package_layout().dram_chiplets.size(), 2u);
    EXPECT_EQ(desc->get_package_layout().dram_chiplets[1].smc, tt_xy_pair(1, 1));

    try {
        (void)SocDescriptor(desc, {.noc_translation_enabled = false});
        ADD_FAILURE() << "Expected a RuntimeError";
    } catch (const error::UmdException<error::RuntimeError>& e) {
        const std::string message = e.what();
        EXPECT_NE(message.find("full grid"), std::string::npos) << message;
        EXPECT_NE(message.find("missing grid positions: [(0, 2), (1, 2), (2, 1)]"), std::string::npos) << message;
    }
}
