// SPDX-FileCopyrightText: © 2023 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// This file holds Cluster specific API examples.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>  // for std::getenv
#include <cstring>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <tt-logger/tt-logger.hpp>
#include <unordered_set>
#include <vector>

#include "test_utils/setup_risc_cores.hpp"
#include "tests/test_utils/device_test_utils.hpp"
#include "tests/test_utils/test_api_common.hpp"
#include "tt-umd-workload/cluster.hpp"
#include "tt-umd/arch/architecture_implementation.hpp"
#include "tt-umd/cluster_descriptor.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/cluster_types.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/xy_pair.hpp"

using namespace tt::umd;

// These tests are intended to be run with the same code on all kinds of systems:
// N150. N300
// Galaxy.
// They also support TTSim simulation when TT_UMD_SIMULATOR env var is set.

constexpr std::uint32_t L1_BARRIER_BASE = 12;
constexpr std::uint32_t ETH_BARRIER_BASE = 256 * 1024 - 32;
constexpr std::uint32_t DRAM_BARRIER_BASE = 0;

std::vector<ClusterOptions> get_cluster_options_for_param_test() {
    constexpr const char* TT_UMD_SIMULATOR_ENV = "TT_UMD_SIMULATOR";
    std::vector<ClusterOptions> options;
    options.push_back(ClusterOptions{.chip_type = ChipType::SILICON});
    if (const char* sim_path = std::getenv(TT_UMD_SIMULATOR_ENV)) {
        options.push_back(test_utils::get_default_sim_cluster_options(sim_path));
    }
    return options;
}

class TestDeviceIOFixture : public ::testing::TestWithParam<CoreType> {};

TEST_P(TestDeviceIOFixture, SimpleIOAllTargets) {
    const CoreType core_type = GetParam();
    std::unique_ptr<Cluster> umd_cluster = test_utils::make_default_test_cluster();

    // Initialize random data.
    size_t data_size = 1024;
    std::vector<uint8_t> data(data_size, 0);
    std::iota(data.begin(), data.end(), uint8_t{0});

    // Setup memory barrier addresses.
    // Some default values are set during construction of UMD, but you can override them.
    umd_cluster->set_barrier_address_params({L1_BARRIER_BASE, ETH_BARRIER_BASE, DRAM_BARRIER_BASE});

    for (auto chip_id : umd_cluster->get_target_device_ids()) {
        const SocDescriptor& soc_desc = umd_cluster->get_soc_descriptor(chip_id);
        const auto& cores = soc_desc.get_cores(core_type);

        const CoreCoord& any_core = cores[0];

        std::cout << "Writing to chip " << chip_id << " core " << any_core.str() << std::endl;

        umd_cluster->write_to_device(data.data(), data_size, chip_id, any_core, SAFE_IO_L1_ADDRESS);

        umd_cluster->wait_for_non_mmio_flush(chip_id);
    }

    // Now read back the data.
    for (auto chip_id : umd_cluster->get_target_device_ids()) {
        const SocDescriptor& soc_desc = umd_cluster->get_soc_descriptor(chip_id);
        const auto& cores = soc_desc.get_cores(core_type);

        const CoreCoord& any_core = cores[0];

        std::cout << "Reading from chip " << chip_id << " core " << any_core.str() << std::endl;

        std::vector<uint8_t> readback_data(data_size, 0);
        umd_cluster->read_from_device(readback_data.data(), chip_id, any_core, SAFE_IO_L1_ADDRESS, data_size);

        ASSERT_EQ(data, readback_data);
    }
}

TEST_P(TestDeviceIOFixture, RemoteFlush) {
    const CoreType core_type = GetParam();
    std::unique_ptr<Cluster> umd_cluster = test_utils::make_default_test_cluster();

    const ClusterDescriptor* cluster_desc = umd_cluster->get_cluster_description();

    size_t data_size = 1024;
    std::vector<uint8_t> data(data_size, 0);

    // Setup memory barrier addresses.
    // Some default values are set during construction of UMD, but you can override them.
    umd_cluster->set_barrier_address_params({L1_BARRIER_BASE, ETH_BARRIER_BASE, DRAM_BARRIER_BASE});

    for (auto chip_id : umd_cluster->get_target_remote_device_ids()) {
        const SocDescriptor& soc_desc = umd_cluster->get_soc_descriptor(chip_id);
        const auto& cores = soc_desc.get_cores(core_type);

        const CoreCoord& any_core = cores[0];

        if (!cluster_desc->is_chip_remote(chip_id)) {
            std::cout << "Chip " << chip_id << " skipped because it is not a remote chip." << std::endl;
            continue;
        }

        if (soc_desc.get_arch() != tt::ARCH::WORMHOLE_B0) {
            std::cout << "Skipping remote chip " << chip_id << " because it is not a wormhole_b0 chip." << std::endl;
            continue;
        }

        std::cout << "Writing to chip " << chip_id << " core " << any_core.str() << std::endl;
        umd_cluster->write_to_device(data.data(), data_size, chip_id, any_core, 0);

        std::cout << "Waiting for remote chip flush " << chip_id << std::endl;
        umd_cluster->wait_for_non_mmio_flush(chip_id);

        std::cout << "Reading from chip " << chip_id << " core " << any_core.str() << std::endl;
        std::vector<uint8_t> readback_data(data_size, 0);
        umd_cluster->read_from_device(readback_data.data(), chip_id, any_core, 0, data_size);

        ASSERT_EQ(data, readback_data);
    }
}

TEST_P(TestDeviceIOFixture, SimpleIOSpecificDevices) {
    const CoreType core_type = GetParam();
    std::unique_ptr<Cluster> umd_cluster = test_utils::make_default_test_cluster(ClusterOptions{
        .target_devices = {0},
    });

    // Initialize random data.
    size_t data_size = 1024;
    std::vector<uint8_t> data(data_size, 0);
    std::iota(data.begin(), data.end(), uint8_t{0});

    // Setup memory barrier addresses.
    // Some default values are set during construction of UMD, but you can override them.
    umd_cluster->set_barrier_address_params({L1_BARRIER_BASE, ETH_BARRIER_BASE, DRAM_BARRIER_BASE});

    for (auto chip_id : umd_cluster->get_target_device_ids()) {
        const SocDescriptor& soc_desc = umd_cluster->get_soc_descriptor(chip_id);
        const auto& cores = soc_desc.get_cores(core_type);

        const CoreCoord& any_core = cores[0];

        std::cout << "Writing to chip " << chip_id << " core " << any_core.str() << std::endl;

        umd_cluster->write_to_device(data.data(), data_size, chip_id, any_core, SAFE_IO_L1_ADDRESS);

        umd_cluster->wait_for_non_mmio_flush(chip_id);
    }

    // Now read back the data.
    for (auto chip_id : umd_cluster->get_target_device_ids()) {
        const SocDescriptor& soc_desc = umd_cluster->get_soc_descriptor(chip_id);
        const auto& cores = soc_desc.get_cores(core_type);

        const CoreCoord& any_core = cores[0];

        std::cout << "Reading from chip " << chip_id << " core " << any_core.str() << std::endl;

        std::vector<uint8_t> readback_data(data_size, 0);
        umd_cluster->read_from_device(readback_data.data(), chip_id, any_core, SAFE_IO_L1_ADDRESS, data_size);

        ASSERT_EQ(data, readback_data);
    }
}

TEST_P(TestDeviceIOFixture, DynamicTLB_RW) {
    // Don't use any static TLBs in this test. All writes go through a dynamic TLB that needs
    // to be reconfigured for each transaction
    const CoreType core_type = GetParam();

    std::unique_ptr<Cluster> cluster =
        test_utils::make_default_test_cluster(ClusterOptions{.num_host_mem_ch_per_mmio_device = 1});

    std::vector<uint32_t> vector_to_write = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
    std::vector<uint32_t> zeros = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    std::vector<uint32_t> readback_vec = zeros;

    static constexpr uint32_t num_loops = 100;

    for (const ChipId chip : cluster->get_target_device_ids()) {
        std::uint32_t address = SAFE_IO_L1_ADDRESS;
        // Write to each core a 100 times at different statically mapped addresses.
        const SocDescriptor& soc_desc = cluster->get_soc_descriptor(chip);
        const auto& cores = soc_desc.get_cores(core_type);

        for (int loop = 0; loop < num_loops; loop++) {
            for (const auto& core : cores) {
                cluster->write_to_device(
                    vector_to_write.data(), vector_to_write.size() * sizeof(std::uint32_t), chip, core, address);

                // Barrier to ensure that all writes over ethernet were commited.
                cluster->wait_for_non_mmio_flush();
                cluster->read_from_device(readback_vec.data(), chip, core, address, 40);

                ASSERT_EQ(vector_to_write, readback_vec)
                    << "Vector read back from core " << core.x << "-" << core.y << "does not match what was written";

                cluster->wait_for_non_mmio_flush();

                cluster->write_to_device(zeros.data(), zeros.size() * sizeof(std::uint32_t), chip, core, address);

                cluster->wait_for_non_mmio_flush();

                readback_vec = zeros;
            }
            address += 0x20;  // Increment by uint32_t size for each write
        }
    }
    cluster->close_device();
}

TEST_F(TestDeviceIOFixture, TestDmaMulticastWrite) {
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    const tt_xy_pair grid_size = cluster->get_soc_descriptor(0).get_grid_size(CoreType::TENSIX);

    const CoreCoord start_tensix = CoreCoord(0, 0, CoreType::TENSIX, CoordSystem::LOGICAL);
    const CoreCoord end_tensix = CoreCoord(grid_size.x - 1, grid_size.y - 1, CoreType::TENSIX, CoordSystem::LOGICAL);

    constexpr uint64_t address = 0;
    constexpr size_t data_size = 256;
    std::vector<uint8_t> write_data(data_size, 0);
    for (std::size_t i = 0; i < data_size; i++) {
        write_data[i] = (uint8_t)i;
    }

    for (uint32_t x = 0; x < grid_size.x; x++) {
        for (uint32_t y = 0; y < grid_size.y; y++) {
            std::vector<uint8_t> zeros(data_size, 0);
            cluster->write_to_device(
                zeros.data(), zeros.size(), 0, CoreCoord(x, y, CoreType::TENSIX, CoordSystem::LOGICAL), address);

            std::vector<uint8_t> readback(data_size, 1);
            cluster->read_from_device(
                readback.data(), 0, CoreCoord(x, y, CoreType::TENSIX, CoordSystem::LOGICAL), address, readback.size());

            EXPECT_EQ(zeros, readback);
        }
    }

    cluster->dma_multicast_write(write_data.data(), write_data.size(), 0, start_tensix, end_tensix, address);

    for (uint32_t x = 0; x < grid_size.x; x++) {
        for (uint32_t y = 0; y < grid_size.y; y++) {
            std::vector<uint8_t> readback(data_size, 0);
            cluster->read_from_device(
                readback.data(), 0, CoreCoord(x, y, CoreType::TENSIX, CoordSystem::LOGICAL), address, readback.size());

            EXPECT_EQ(write_data, readback);
        }
    }
}

// Multicasts over noc from logical Tensix core start to logical Tensix core end, which must be opposite corners of the
// rectangle (0,0)-(1,1) in the order that NOC needs. Checks that all four of its cores are written, and none of the
// Tensix cores just past it in x, in y, or on both axes, which a multicast that wraps around the grid would reach.
static void check_multicast_to_sub_rectangle(Cluster& cluster, NocId noc, tt_xy_pair start, tt_xy_pair end) {
    const ChipId chip = *cluster.get_target_mmio_device_ids().begin();
    TTDevice* tt_device = cluster.get_chip(chip)->get_tt_device();
    const SocDescriptor& soc = cluster.get_soc_descriptor(chip);

    auto tensix = [&soc](size_t x, size_t y) {
        return soc.translate_coord_to(CoreCoord(x, y, CoreType::TENSIX, CoordSystem::LOGICAL), CoordSystem::TRANSLATED);
    };
    const std::vector<CoreCoord> inside = {tensix(0, 0), tensix(1, 0), tensix(0, 1), tensix(1, 1)};
    const std::vector<CoreCoord> outside = {tensix(2, 0), tensix(0, 2), tensix(2, 2)};

    constexpr uint64_t address = SAFE_IO_L1_ADDRESS;
    const std::vector<uint32_t> zeros = {0, 0, 0, 0};
    const std::vector<uint32_t> data = {0xCAFE0001, 0xCAFE0002, 0xCAFE0003, 0xCAFE0004};
    const size_t size = data.size() * sizeof(uint32_t);

    // Clearing and reading back use the multicast's NOC, as accesses on different NOCs are not ordered.
    for (const CoreCoord& core : inside) {
        tt_device->write_data(zeros.data(), core, address, size, noc);
    }
    for (const CoreCoord& core : outside) {
        tt_device->write_data(zeros.data(), core, address, size, noc);
    }

    tt_device->write_to_core_range(data.data(), size, tensix(start.x, start.y), tensix(end.x, end.y), address, noc);

    std::vector<uint32_t> readback(4);
    for (const CoreCoord& core : inside) {
        tt_device->read_data(readback.data(), core, address, size, noc);
        EXPECT_EQ(readback, data) << "Tensix core " << core.str() << " inside the rectangle was not written.";
    }
    for (const CoreCoord& core : outside) {
        tt_device->read_data(readback.data(), core, address, size, noc);
        EXPECT_EQ(readback, zeros) << "Tensix core " << core.str() << " outside the rectangle was written.";
    }
}

// NOC0 multicasts from the top-left corner to the bottom-right one.
TEST_F(TestDeviceIOFixture, MulticastWriteSubRectangle) {
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();
    test_utils::safe_test_cluster_start(cluster.get());

    check_multicast_to_sub_rectangle(*cluster, NocId::NOC0, {0, 0}, {1, 1});
}

// NOC1 runs the other way, so it multicasts from the bottom-right corner to the top-left one.
TEST_F(TestDeviceIOFixture, MulticastWriteSubRectangleNoc1) {
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();
    if (cluster->get_soc_descriptor(0).get_arch() == tt::ARCH::QUASAR) {
        GTEST_SKIP() << "Quasar has no NOC1.";
    }
    test_utils::safe_test_cluster_start(cluster.get());

    check_multicast_to_sub_rectangle(*cluster, NocId::NOC1, {1, 1}, {0, 0});
}

// A multicast to the whole Tensix grid leaves every DRAM and ETH core untouched, including those inside its span.
// The DRAM and ETH cores are only read, never written: ETH cores run firmware.
TEST_F(TestDeviceIOFixture, MulticastWriteSkipsNonTensixCores) {
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();
    test_utils::safe_test_cluster_start(cluster.get());
    const ChipId chip = *cluster->get_target_device_ids().begin();
    TTDevice* tt_device = cluster->get_chip(chip)->get_tt_device();
    const SocDescriptor& soc = cluster->get_soc_descriptor(chip);

    std::vector<CoreCoord> non_tensix_cores = soc.get_cores(CoreType::DRAM, CoordSystem::TRANSLATED);
    const std::vector<CoreCoord> eth_cores = soc.get_cores(CoreType::ETH, CoordSystem::TRANSLATED);
    non_tensix_cores.insert(non_tensix_cores.end(), eth_cores.begin(), eth_cores.end());

    constexpr uint64_t address = SAFE_IO_L1_ADDRESS;
    const std::vector<uint32_t> zeros = {0, 0, 0, 0};
    const std::vector<uint32_t> data = {0xCAFE0001, 0xCAFE0002, 0xCAFE0003, 0xCAFE0004};
    const size_t size = data.size() * sizeof(uint32_t);

    std::vector<std::vector<uint32_t>> originals(non_tensix_cores.size(), std::vector<uint32_t>(data.size()));
    for (size_t i = 0; i < non_tensix_cores.size(); ++i) {
        tt_device->read_data(originals[i].data(), non_tensix_cores[i], address, size);
    }

    const tt_xy_pair grid = soc.get_grid_size(CoreType::TENSIX);
    const CoreCoord first_tensix =
        soc.translate_coord_to(CoreCoord(0, 0, CoreType::TENSIX, CoordSystem::LOGICAL), CoordSystem::TRANSLATED);
    const CoreCoord last_tensix = soc.translate_coord_to(
        CoreCoord(grid.x - 1, grid.y - 1, CoreType::TENSIX, CoordSystem::LOGICAL), CoordSystem::TRANSLATED);

    // Clear the core checked below, so data left by an earlier run cannot pass for the multicast.
    tt_device->write_data(zeros.data(), last_tensix, address, size);
    tt_device->wait_for_non_mmio_flush();

    tt_device->write_to_core_range(data.data(), size, first_tensix, last_tensix, address);
    tt_device->wait_for_non_mmio_flush();

    std::vector<uint32_t> readback(data.size());
    tt_device->read_data(readback.data(), last_tensix, address, size);
    ASSERT_EQ(readback, data) << "The multicast did not reach Tensix core " << last_tensix.str() << ".";
    for (size_t i = 0; i < non_tensix_cores.size(); ++i) {
        tt_device->read_data(readback.data(), non_tensix_cores[i], address, size);
        EXPECT_EQ(readback, originals[i]) << non_tensix_cores[i].str() << " was written by a Tensix multicast.";
    }
}

class TestMulticastWriteFixture : public ::testing::TestWithParam<std::tuple<bool, bool, bool>> {};

// Parametrized over (use_noc0, full_grid, sysmem_enabled):
//   use_noc0       - true: NOC0 coordinates; false: translated coordinates
//   full_grid      - true: multicast spans the entire chip grid; false: isolated single-core multicast
//   sysmem_enabled - true: 1 host mem channel (needed for remote chips); false: 0 (fallback path)
// For full_grid+NOC0 the range is {0,0}–{grid_size-1}; for full_grid+translated the tensix corners are used.
// Bystander verification is only performed for isolated-core multicasts.
TEST_P(TestMulticastWriteFixture, TestMulticastWrite) {
    auto [use_noc0, full_grid, sysmem_enabled] = GetParam();

    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster(
        ClusterOptions{.num_host_mem_ch_per_mmio_device = sysmem_enabled ? 1 : 0});

    const ChipId first_chip = *cluster->get_target_device_ids().begin();
    if (use_noc0 && cluster->get_soc_descriptor(first_chip).get_arch() == tt::ARCH::BLACKHOLE) {
        GTEST_SKIP() << "Blackhole does not support NOC0 multicast.";
    }

    test_utils::safe_test_cluster_start(cluster.get());

    constexpr uint64_t address = SAFE_IO_L1_ADDRESS;
    constexpr size_t num_words = 10;
    constexpr size_t data_size = num_words * sizeof(uint32_t);

    // Check TENSIX cores on other chips, to make sure that the multicast write is not affecting them.
    // This loop initializes a collection of chip ids and cores to use.
    std::vector<std::pair<ChipId, CoreCoord>> other_chip_bystander_cores;
    for (const ChipId cid : cluster->get_target_device_ids()) {
        const SocDescriptor& soc = cluster->get_soc_descriptor(cid);
        for (const CoreCoord& c : get_tensix_corners(soc)) {
            other_chip_bystander_cores.emplace_back(cid, c);
        }
    }

    for (const ChipId chip_id : cluster->get_target_device_ids()) {
        log_info(
            LogUMD,
            "Testing {} {} multicast writes on chip {} remote: {} sysmem_enabled: {}",
            use_noc0 ? "NOC0" : "translated",
            full_grid ? "full-grid" : "single-core",
            chip_id,
            cluster->get_cluster_description()->is_chip_remote(chip_id),
            sysmem_enabled);

        TTDevice* tt_device = cluster->get_chip(chip_id)->get_tt_device();
        const SocDescriptor& soc_desc = cluster->get_soc_descriptor(chip_id);

        // Fill up representative cores, which will be used for this test. It is assumed this covers all cases of
        // significance.
        std::vector<CoreCoord> representative_cores = get_tensix_corners(soc_desc);
        // Note: For ARC and PCIE the data could change on its own. And if something is wrong with the tests, it can be
        // really messy to actually end up writing something wrong to them. So we don't test them, but the multicasts
        // are definitelly not expected to land on them.
        // A single-core multicast targets the core itself, and multicast corners must be Tensix cores, so DRAM and ETH
        // cores are only checked as untouched by the full-grid multicast.
        for (const CoreType ct : {CoreType::DRAM, CoreType::ETH}) {
            const auto cores = soc_desc.get_cores(ct, CoordSystem::TRANSLATED);
            if (full_grid && !cores.empty()) {
                representative_cores.push_back(cores[0]);
            }
        }

        // Keep one bystander TENSIX core on the same chip. This is used to verify when sending multicast to one TENSIX
        // it doesn't spill to another.
        CoreCoord bystander_tensix_core;
        std::vector<uint32_t> bystander_original(num_words, 0);
        if (!full_grid) {
            for (const auto& c : soc_desc.get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED)) {
                if (std::find(representative_cores.begin(), representative_cores.end(), c) ==
                    representative_cores.end()) {
                    bystander_tensix_core = c;
                    break;
                }
            }
            ASSERT_NE(bystander_tensix_core.core_type, CoreType::UNSPECIFIED)
                << "No bystander TENSIX core found on chip " << chip_id;
            tt_device->read_data(bystander_original.data(), bystander_tensix_core, address, data_size);
        }

        // Fill up values from other chips, before we multicast, to have values to compare against afterwards.
        std::vector<std::vector<uint32_t>> other_chip_bystander_originals(other_chip_bystander_cores.size());
        for (size_t i = 0; i < other_chip_bystander_cores.size(); ++i) {
            const auto& [bystander_chip, bystander_core] = other_chip_bystander_cores[i];
            if (bystander_chip == chip_id) {
                continue;
            }
            other_chip_bystander_originals[i].resize(num_words);
            cluster->get_chip(bystander_chip)
                ->get_tt_device()
                ->read_data(other_chip_bystander_originals[i].data(), bystander_core, address, data_size);
        }

        for (const CoreCoord& core : representative_cores) {
            std::vector<uint32_t> original(num_words);
            tt_device->read_data(original.data(), core, address, data_size);

            std::vector<uint32_t> write_data = original;
            for (uint32_t& v : write_data) {
                v++;
            }

            const CoreCoord multicast_coord =
                soc_desc.translate_coord_to(core, use_noc0 ? CoordSystem::NOC0 : CoordSystem::TRANSLATED);
            if (full_grid) {
                log_info(LogUMD, "Multicast to full grid from coord {} on chip {}", multicast_coord.str(), chip_id);
                tt_device->write_to_core_range(write_data.data(), data_size, address);
                tt_device->wait_for_non_mmio_flush();
            } else {
                log_info(LogUMD, "Multicast to core {} on chip {}", multicast_coord.str(), chip_id);
                tt_device->write_to_core_range(write_data.data(), data_size, multicast_coord, multicast_coord, address);
                tt_device->wait_for_non_mmio_flush();
            }

            std::vector<uint32_t> readback(num_words);
            tt_device->read_data(readback.data(), core, address, data_size);

            // We expect from multicast API to affect only TENSIX cores, and no other cores.
            if (core.core_type == CoreType::TENSIX) {
                EXPECT_EQ(write_data, readback) << "TENSIX core " << core.str() << " on chip " << chip_id
                                                << " should have received the multicast write.";
                if (!full_grid) {
                    std::vector<uint32_t> bystander_readback(num_words, 0);
                    tt_device->read_data(bystander_readback.data(), bystander_tensix_core, address, data_size);
                    EXPECT_EQ(bystander_original, bystander_readback)
                        << "Bystander TENSIX core " << bystander_tensix_core.str() << " on chip " << chip_id
                        << " should not have been modified by the multicast write targeting " << multicast_coord.str();
                }
            } else {
                EXPECT_EQ(original, readback) << "Non-TENSIX core " << core.str() << " on chip " << chip_id
                                              << " should not have been modified by the multicast write.";
            }
        }

        // Now verify that no cores on other chips have been overwritten.
        for (size_t i = 0; i < other_chip_bystander_cores.size(); ++i) {
            const auto& [bystander_chip, bystander_core] = other_chip_bystander_cores[i];
            if (bystander_chip == chip_id) {
                continue;
            }
            std::vector<uint32_t> bystander_readback(num_words);
            cluster->get_chip(bystander_chip)
                ->get_tt_device()
                ->read_data(bystander_readback.data(), bystander_core, address, data_size);
            EXPECT_EQ(other_chip_bystander_originals[i], bystander_readback)
                << "Other-chip bystander core " << bystander_core.str() << " on chip " << bystander_chip
                << " should not have been modified by multicast write on chip " << chip_id;
        }
    }
}

// Every combination, including the NOC0 ones Blackhole cannot serve. Which architecture is under
// test is not knowable here -- these run before any cluster exists, and PCI enumeration reports no
// architecture at all on a runner whose only device is a simulator -- so the test skips those once
// it has a cluster to ask.
static std::vector<std::tuple<bool, bool, bool>> get_multicast_write_params() {
    std::vector<std::tuple<bool, bool, bool>> params;
    for (bool use_noc0 : {false, true}) {
        for (bool full_grid : {false, true}) {
            for (bool sysmem_enabled : {false, true}) {
                params.emplace_back(use_noc0, full_grid, sysmem_enabled);
            }
        }
    }
    return params;
}

INSTANTIATE_TEST_SUITE_P(
    AllCombinations,
    TestMulticastWriteFixture,
    ::testing::ValuesIn(get_multicast_write_params()),
    [](const ::testing::TestParamInfo<std::tuple<bool, bool, bool>>& info) {
        return std::string(std::get<0>(info.param) ? "NOC0" : "Translated") + "_" +
               (std::get<1>(info.param) ? "FullGrid" : "SingleCore") + "_" +
               (std::get<2>(info.param) ? "SysmemEnabled" : "SysmemDisabled");
    });

TEST_P(ClusterReadWriteL1Test, ReadWriteL1) {
    const ClusterOptions& options = GetParam();
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster(options);

    if (options.chip_type == ChipType::SIMULATION) {
        cluster->start_device({.init_device = true});
    }

    auto test_size = cluster->get_soc_descriptor(0).get_worker_l1_size() - SAFE_IO_L1_ADDRESS;

    std::vector<uint8_t> zero_data(test_size, 0);
    std::vector<uint8_t> data(test_size, 0);
    std::iota(data.begin(), data.end(), uint8_t{0});

    // Set elements to 1 since the first readback will be of zero data, so want to confirm that
    // elements actually changed.
    std::vector<uint8_t> readback_data(test_size, 1);

    for (auto chip_id : cluster->get_target_device_ids()) {
        const CoreCoord tensix_core = cluster->get_soc_descriptor(chip_id).get_cores(CoreType::TENSIX)[0];

        // Zero out L1 from SAFE_IO_L1_ADDRESS onwards.
        cluster->write_to_device(zero_data.data(), test_size, chip_id, tensix_core, SAFE_IO_L1_ADDRESS);

        cluster->wait_for_non_mmio_flush(chip_id);

        cluster->read_from_device(readback_data.data(), chip_id, tensix_core, SAFE_IO_L1_ADDRESS, test_size);

        EXPECT_EQ(zero_data, readback_data);

        cluster->write_to_device(data.data(), test_size, chip_id, tensix_core, SAFE_IO_L1_ADDRESS);

        cluster->wait_for_non_mmio_flush(chip_id);

        cluster->read_from_device(readback_data.data(), chip_id, tensix_core, SAFE_IO_L1_ADDRESS, test_size);

        EXPECT_EQ(data, readback_data);
    }
}

// Touch the ends of a range rather than streaming it: on the emulator a single 4 MB transfer
// already dominates a run, so covering 1 GB of DRAM by filling it is not viable. A wrong window
// stride shows up at the top of a range, which is what these probe.
TEST_P(ClusterReadWriteL1Test, ReadWriteL1AcrossItsRange) {
    const ClusterOptions& options = GetParam();
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster(options);

    if (options.chip_type == ChipType::SIMULATION) {
        cluster->start_device({.init_device = true});
    }

    for (auto chip_id : cluster->get_target_device_ids()) {
        const SocDescriptor& soc_desc = cluster->get_soc_descriptor(chip_id);
        const CoreCoord tensix_core = soc_desc.get_cores(CoreType::TENSIX)[0];
        const uint64_t l1_size = static_cast<uint64_t>(soc_desc.get_worker_l1_size());
        // Room for the block at SAFE_IO_L1_ADDRESS and the one at the top without the two overlapping.
        ASSERT_GT(l1_size, SAFE_IO_L1_ADDRESS + 2 * BLOCK_SIZE);

        expect_round_trip(*cluster, chip_id, tensix_core, SAFE_IO_L1_ADDRESS, 0x11);
        expect_round_trip(*cluster, chip_id, tensix_core, l1_size / 2, 0x22);
        expect_round_trip(*cluster, chip_id, tensix_core, l1_size - BLOCK_SIZE, 0x33);
    }
}

TEST_P(ClusterReadWriteL1Test, ReadWriteDramAcrossItsRange) {
    const ClusterOptions& options = GetParam();
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster(options);

    if (options.chip_type == ChipType::SIMULATION) {
        cluster->start_device({.init_device = true});
    }

    for (auto chip_id : cluster->get_target_device_ids()) {
        const SocDescriptor& soc_desc = cluster->get_soc_descriptor(chip_id);
        const std::vector<CoreCoord>& dram_cores = soc_desc.get_cores(CoreType::DRAM);
        ASSERT_FALSE(dram_cores.empty());
        const uint64_t bank_size = soc_desc.get_dram_bank_size();
        // Room for the block at the bottom of the bank and the one at the top without the two overlapping.
        ASSERT_GT(bank_size, 2 * BLOCK_SIZE);

        expect_round_trip(*cluster, chip_id, dram_cores[0], 0x0, 0x44);
        expect_round_trip(*cluster, chip_id, dram_cores[0], bank_size / 2, 0x55);
        expect_round_trip(*cluster, chip_id, dram_cores[0], bank_size - BLOCK_SIZE, 0x66);
    }
}

// Each channel gets its own pattern, so two channels resolving to one bank fails rather than
// passing on the second write happening to match.
TEST_P(ClusterReadWriteL1Test, ReadWriteEveryDramChannel) {
    const ClusterOptions& options = GetParam();
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster(options);

    if (options.chip_type == ChipType::SIMULATION) {
        cluster->start_device({.init_device = true});
    }

    for (auto chip_id : cluster->get_target_device_ids()) {
        const SocDescriptor& soc_desc = cluster->get_soc_descriptor(chip_id);
        const std::vector<CoreCoord>& dram_cores = soc_desc.get_cores(CoreType::DRAM);
        ASSERT_FALSE(dram_cores.empty());

        // What one channel was given, so its readback has something to be checked against.
        struct ChannelProbe {
            CoreCoord core;
            std::array<uint8_t, BLOCK_SIZE> data;
        };

        std::vector<ChannelProbe> probes;

        // One core per channel: LOGICAL x is the channel, so take the first core of each.
        for (const CoreCoord& core : dram_cores) {
            const CoreCoord logical = soc_desc.translate_coord_to(core, CoordSystem::LOGICAL);
            if (logical.y != 0) {
                continue;
            }
            ChannelProbe& probe = probes.emplace_back(ChannelProbe{core, {}});
            fill_block(probe.data, logical.x * 7 + 1);
            cluster->write_to_device(probe.data.data(), BLOCK_SIZE, chip_id, core, 0x0);
        }
        ASSERT_FALSE(probes.empty());
        cluster->wait_for_non_mmio_flush(chip_id);

        for (const ChannelProbe& probe : probes) {
            SCOPED_TRACE(fmt::format("dram core {}", probe.core.str()));
            readback_.fill(0);
            cluster->read_from_device(readback_.data(), chip_id, probe.core, 0x0, BLOCK_SIZE);
            EXPECT_EQ(probe.data, readback_);
        }
    }
}

// Instantiate the test suite AFTER all TEST_P definitions.
INSTANTIATE_TEST_SUITE_P(
    SiliconAndSimulationCluster,
    ClusterReadWriteL1Test,
    ::testing::ValuesIn(get_cluster_options_for_param_test()),
    [](const ::testing::TestParamInfo<ClusterOptions>& info) {
        switch (info.param.chip_type) {
            case ChipType::SILICON:
                return "Silicon";
            case ChipType::SIMULATION:
                return "Simulation";
            default:
                return "Unknown";
        }
    });

/**
 * This is a basic DMA test -- not using the PCIe controller's DMA engine, but
 * rather using the ability of the NOC to access the host system bus via traffic
 * to the PCIe block.
 *
 * sysmem means memory in the host that has been mapped for device access.
 *
 * 1. Fills sysmem with a random pattern.
 * 2. Uses PCIe block to read sysmem at various offsets.
 * 3. Verifies that the data read matches the data written.
 * 4. Zeros out sysmem (via hardware write) at various offsets.
 * 5. Verifies that the offsets have been zeroed from host's perspective.
 */
TEST_F(TestDeviceIOFixture, SysmemReadWrite) {
    constexpr size_t ONE_GIG = 1ULL << 30;
    constexpr uint64_t ALIGNMENT = sizeof(uint32_t);

    uint16_t channels;
    uint16_t channels_to_test;
    if (is_simulation_test()) {
        channels = 4;
        channels_to_test = 1;
    } else {
        const bool is_vm = test_utils::is_virtual_machine();
        const bool has_iommu = test_utils::is_iommu_available();
        channels = is_vm ? 1 : has_iommu ? 3 : 1;
        channels_to_test = channels;
    }

    std::unique_ptr<Cluster> cluster =
        test_utils::make_default_test_cluster(ClusterOptions{.num_host_mem_ch_per_mmio_device = channels});
    if (cluster->get_soc_descriptor(0).get_arch() == tt::ARCH::QUASAR) {
        GTEST_SKIP() << "Skipping the test for quasar since Sysmem is not supported yet.";
    }

    auto random_address_between = [&](uint64_t lo, uint64_t hi) -> uint64_t {
        static std::random_device rd;
        static std::mt19937_64 gen(rd());
        std::uniform_int_distribution<uint64_t> dis(lo, hi);
        return dis(gen);
    };

    test_utils::safe_test_cluster_start(cluster.get());

    // Exercise more than chip 0's sysmem: on a multi-MMIO system (e.g. P300 / bh_x2) this is what
    // actually validates the host-DMA routing model, since each chip's DMA must land in *its own*
    // host window. Two chips are enough - each fills its host buffer with a chip-distinct pattern, so
    // a misrouted DMA (landing in the other chip's window, or aliasing host_base 0) already surfaces
    // as a readback mismatch. Every further chip only repeats that check, and it is not cheap: a
    // 1 GiB fill plus a full offset sweep per chip and channel. On an all-MMIO Galaxy (32 MMIO chips,
    // 3 channels each) the unbounded sweep was the single slowest test in the suite.
    static constexpr size_t MAX_MMIO_CHIPS_TO_TEST = 2;
    const auto all_mmio_chips = cluster->get_target_mmio_device_ids();
    const std::vector<ChipId> mmio_chips(
        all_mmio_chips.begin(),
        std::next(all_mmio_chips.begin(), std::min(MAX_MMIO_CHIPS_TO_TEST, all_mmio_chips.size())));
    for (const ChipId mmio_chip_id : mmio_chips) {
        const auto pci_cores = cluster->get_soc_descriptor(mmio_chip_id).get_cores(CoreType::PCIE);
        const auto pcie_core = pci_cores.at(0);
        const auto base_address = cluster->get_sysmem_window_noc_base(mmio_chip_id);

        // Distinct per-chip sentinel so a misrouted DMA (landing in another chip's window, or aliasing
        // host_base 0) surfaces as a readback mismatch instead of coincidentally matching.
        const uint32_t chip_pattern = 0xDEAD'BEEFu + static_cast<uint32_t>(mmio_chip_id);

        for (uint16_t channel = 0; channel < channels_to_test; channel++) {
            uint8_t* sysmem = static_cast<uint8_t*>(cluster->host_dma_address(/*offset=*/0, mmio_chip_id, channel));

            ASSERT_NE(sysmem, nullptr);

            if (is_simulation_test()) {
                // Sim only reads offset 0x0 (test_offsets == {0x0}); fill just the first page rather than a
                // byte-at-a-time 1 GiB loop, which is slow and can time out CI.
                for (size_t i = 0; i + sizeof(chip_pattern) <= 0x1000; i += sizeof(chip_pattern)) {
                    std::memcpy(&sysmem[i], &chip_pattern, sizeof(chip_pattern));
                }
            } else {
                test_utils::fill_with_random_bytes(sysmem, ONE_GIG);
            }

            std::vector<uint64_t> test_offsets;
            if (is_simulation_test()) {
                test_offsets = {0x0};
            } else {
                test_offsets = {
                    0x0,
                    (ONE_GIG / 4) - 0x1000,
                    (ONE_GIG / 4) - 0x0004,
                    (ONE_GIG / 4),
                    (ONE_GIG / 4) + 0x0004,
                    (ONE_GIG / 4) + 0x1000,
                    (ONE_GIG / 2) - 0x1000,
                    (ONE_GIG / 2) - 0x0004,
                    (ONE_GIG / 2),
                    (ONE_GIG / 2) + 0x0004,
                    (ONE_GIG / 2) + 0x1000,
                    (ONE_GIG - 0x1000),
                    (ONE_GIG - 0x0004),
                };
                for (size_t i = 0; i < 8192; ++i) {
                    // Upper bound is inclusive; cap so an aligned 4-byte read stays inside the 1 GiB channel.
                    uint64_t address = random_address_between(0, ONE_GIG - sizeof(uint32_t));
                    test_offsets.push_back(address);
                }
            }

            // Read test - read the sysmem at the various offsets.
            for (uint64_t test_offset : test_offsets) {
                uint64_t aligned_offset = (test_offset / ALIGNMENT) * ALIGNMENT;
                uint64_t device_offset = aligned_offset + channel * ONE_GIG;
                uint64_t noc_addr = base_address + device_offset;
                uint32_t expected = 0;
                uint32_t value = 0;

                std::memcpy(&expected, &sysmem[aligned_offset], sizeof(uint32_t));

                cluster->read_from_device(&value, mmio_chip_id, pcie_core, noc_addr, sizeof(uint32_t));

                if (!is_simulation_test() && value != expected) {
                    std::stringstream error_msg;
                    const bool is_vm = test_utils::is_virtual_machine();
                    const bool has_iommu = test_utils::is_iommu_available();
                    error_msg << "Sysmem read mismatch at channel " << channel << ", offset 0x" << std::hex
                              << aligned_offset << std::dec << " (NOC addr 0x" << std::hex << noc_addr << std::dec
                              << ")"
                              << "\n  Configuration: " << (is_vm ? "VM" : "Bare Metal")
                              << ", IOMMU: " << (has_iommu ? "Enabled" : "Disabled") << ", Channels: " << channels
                              << "\n  Expected: 0x" << std::hex << expected << ", Got: 0x" << value << std::dec;

                    if (is_vm && has_iommu) {
                        error_msg << "\n"
                                  << "\n  - VM with IOMMU detected: This is likely a DMA mapping limit issue"
                                  << "\n  - FIX: On the HOST machine, add this kernel boot parameter:"
                                  << "\n      vfio_iommu_type1.dma_entry_limit=4294967295"
                                  << "\n  - After adding the parameter, reboot the HOST (not just the VM)"
                                  << "\n  - Check host dmesg for IO page faults"
                                  << "\n  - Failure at offset >= 255MB strongly indicates dma_entry_limit issue";
                    }

                    FAIL() << error_msg.str();
                } else {
                    EXPECT_EQ(value, expected)
                        << "Sysmem read mismatch at channel " << channel << ", offset 0x" << std::hex << aligned_offset
                        << std::dec << " (NOC addr 0x" << std::hex << noc_addr << std::dec << ")\n"
                        << "Expected: 0x" << std::hex << expected << ", Got: 0x" << value << std::dec;
                }
            }

            // Write test - zero out the sysmem at the various offsets.
            for (uint64_t test_offset : test_offsets) {
                uint64_t aligned_offset = (test_offset / ALIGNMENT) * ALIGNMENT;
                uint64_t device_offset = aligned_offset + channel * ONE_GIG;
                uint64_t noc_addr = base_address + device_offset;
                uint32_t value = 0;
                cluster->write_to_device(&value, sizeof(uint32_t), mmio_chip_id, pcie_core, noc_addr);
                cluster->read_from_device(&value, mmio_chip_id, pcie_core, noc_addr, sizeof(uint32_t));
            }

            // Write test verification - read the sysmem at the various offsets and verify that each has been zeroed.
            for (uint64_t test_offset : test_offsets) {
                uint64_t aligned_offset = (test_offset / ALIGNMENT) * ALIGNMENT;
                uint32_t value = 0xffffffff;
                std::memcpy(&value, &sysmem[aligned_offset], sizeof(uint32_t));
                EXPECT_EQ(value, 0);
            }
        }
    }
}

TEST_F(TestDeviceIOFixture, RegReadWrite) {
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    const CoreCoord tensix_core = cluster->get_soc_descriptor(0).get_cores(CoreType::TENSIX)[0];

    const size_t l1_size = cluster->get_soc_descriptor(0).get_worker_l1_size();

    std::vector<uint8_t> zeros(l1_size - SAFE_IO_L1_ADDRESS, 0);

    cluster->write_to_device(zeros.data(), zeros.size(), 0, tensix_core, SAFE_IO_L1_ADDRESS);

    std::vector<uint8_t> readback_vec(l1_size - SAFE_IO_L1_ADDRESS, 1);
    cluster->read_from_device(readback_vec.data(), 0, tensix_core, SAFE_IO_L1_ADDRESS, readback_vec.size());

    EXPECT_EQ(zeros, readback_vec);

    size_t addr = SAFE_IO_L1_ADDRESS;
    uint32_t value = 0;
    while (addr < l1_size) {
        cluster->write_to_device_reg(&value, sizeof(value), 0, tensix_core, addr);

        if (addr + 4 < l1_size) {
            // Write some garbage after the written register to ensure that
            // readback only reads the intended register.
            uint32_t write_value = 0xDEADBEEF;
            cluster->write_to_device_reg(&write_value, sizeof(write_value), 0, tensix_core, addr + 4);
        }

        uint32_t readback_value = 0;
        cluster->read_from_device_reg(&readback_value, 0, tensix_core, addr, sizeof(readback_value));

        ASSERT_EQ(value, readback_value);

        if (addr + 4 < l1_size) {
            // Ensure that the garbage value is still there.
            uint32_t readback = 0;
            cluster->read_from_device_reg(&readback, 0, tensix_core, addr + 4, sizeof(readback));
            ASSERT_EQ(0xDEADBEEF, readback);
        }

        value += 4;
        addr += 4;
    }
}

TEST_F(TestDeviceIOFixture, WriteDataReadReg) {
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    const CoreCoord tensix_core = cluster->get_soc_descriptor(0).get_cores(CoreType::TENSIX)[0];

    const size_t l1_size = cluster->get_soc_descriptor(0).get_worker_l1_size();
    const size_t test_size = l1_size - SAFE_IO_L1_ADDRESS;

    std::vector<uint32_t> write_data_l1(test_size / 4, 0);
    std::iota(write_data_l1.begin(), write_data_l1.end(), uint32_t{0});

    cluster->write_to_device(
        write_data_l1.data(), write_data_l1.size() * sizeof(uint32_t), 0, tensix_core, SAFE_IO_L1_ADDRESS);

    std::vector<uint32_t> readback_vec(test_size / 4, 0);
    cluster->read_from_device(
        readback_vec.data(), 0, tensix_core, SAFE_IO_L1_ADDRESS, readback_vec.size() * sizeof(uint32_t));

    ASSERT_EQ(write_data_l1, readback_vec);

    for (size_t i = 0; i < test_size / 4; i++) {
        uint32_t readback_value = 0;
        cluster->read_from_device_reg(
            &readback_value, 0, tensix_core, SAFE_IO_L1_ADDRESS + i * 4, sizeof(readback_value));

        ASSERT_EQ(write_data_l1[i], readback_value);
    }
}

// The register accessors on the TTDevice itself, rather than through Cluster. The two are not the
// same path: a Chip may answer register access without ever entering TTDevice's register accessors,
// so only a direct call exercises the TTDevice-level implementation over the device's protocol.
TEST_F(TestDeviceIOFixture, TTDeviceRegReadWrite) {
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    TTDevice* tt_device = cluster->get_tt_device(0);
    const CoreCoord tensix_core = cluster->get_soc_descriptor(0).get_cores(CoreType::TENSIX)[0];

    constexpr uint32_t written_value = 0xABCD1234;
    tt_device->write_ctrl(&written_value, tensix_core, SAFE_IO_L1_ADDRESS, sizeof(written_value));

    uint32_t reg_readback = 0;
    tt_device->read_ctrl(&reg_readback, tensix_core, SAFE_IO_L1_ADDRESS, sizeof(reg_readback));
    EXPECT_EQ(written_value, reg_readback);

    // The bulk path must observe the same memory, whether or not it is the same transport.
    uint32_t bulk_readback = 0;
    tt_device->read_data(&bulk_readback, tensix_core, SAFE_IO_L1_ADDRESS, sizeof(bulk_readback));
    EXPECT_EQ(written_value, bulk_readback);
}

INSTANTIATE_TEST_SUITE_P(
    CoreTypes,
    TestDeviceIOFixture,
    ::testing::Values(CoreType::TENSIX, CoreType::DRAM),
    [](const ::testing::TestParamInfo<CoreType>& info) { return std::string(to_str(info.param)); });

// SMN (System Management Network) read/write round-trip through the NocId::SYSTEM_NOC path.
// SMN is Quasar's system management network and is only reachable on a Quasar simulator, so the
// test skips everywhere else.
TEST(TestDeviceIO, SmnReadWriteRoundTrip) {
    if (!is_simulation_test()) {
        GTEST_SKIP() << "SMN is only available on the Quasar simulator.";
    }

    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();
    if (cluster->get_soc_descriptor(0).arch != tt::ARCH::QUASAR) {
        GTEST_SKIP() << "SMN (NocId::SYSTEM_NOC) exists only on Quasar.";
    }
    cluster->start_device({.init_device = true});

    TTDevice* tt_device = cluster->get_tt_device(0);
    const SocDescriptor& soc_desc = cluster->get_soc_descriptor(0);
    const CoreCoord core =
        soc_desc.translate_coord_to(soc_desc.get_cores(CoreType::TENSIX).at(0), CoordSystem::TRANSLATED);

    // SMN writes require the size to be a multiple of 4 bytes.
    constexpr size_t data_size = 256;
    constexpr uint64_t addr = SAFE_IO_L1_ADDRESS;
    std::vector<uint8_t> write_data(data_size, 0);
    std::iota(write_data.begin(), write_data.end(), uint8_t{0});

    // Selecting SYSTEM_NOC routes write_to_device/read_from_device through the SMN path.
    NocIdSwitcher noc_switcher(NocId::SYSTEM_NOC);
    tt_device->write_data(write_data.data(), core, addr, data_size, NocId::SYSTEM_NOC);

    std::vector<uint8_t> read_data(data_size, 0);
    tt_device->read_data(read_data.data(), core, addr, data_size, NocId::SYSTEM_NOC);

    EXPECT_EQ(write_data, read_data);
}

/**
 * Helper that reads data from a device core using the appropriate mechanism for the
 * current architecture. On Wormhole B0, PCIe DMA reads are required/preferred, so
 * dma_read_from_device is used. On other architectures, the standard read_from_device
 * path is used instead.
 */
void read_data_based_on_architecture(Cluster& cluster, CoreCoord core, void* mem_ptr, uint64_t address, size_t size) {
    if (cluster.get_tt_device(0)->get_arch() == tt::ARCH::WORMHOLE_B0) {
        cluster.dma_read_from_device(mem_ptr, size, 0, core, address);
    } else {
        cluster.read_from_device(mem_ptr, 0, core, address, size);
    }
}

/**
 * Test the PCIe DMA controller by using it to write random fixed-size patterns
 * to 0x0 in several DRAM cores, then reading them back and verifying.
 */
TEST(TestDeviceIO, DMA1) {
    constexpr ChipId chip = 0;
    std::unique_ptr<Cluster> cluster_ptr = test_utils::make_default_test_cluster();
    Cluster& cluster = *cluster_ptr;

    auto& soc_descriptor = cluster.get_soc_descriptor(chip);
    size_t dram_count = soc_descriptor.get_num_dram_channels();
    std::vector<CoreCoord> dram_cores;
    dram_cores.reserve(dram_count);
    for (size_t i = 0; i < dram_count; ++i) {
        dram_cores.push_back(soc_descriptor.get_dram_core_for_channel(static_cast<int>(i), 0, CoordSystem::NOC0));
    }

    // 16.5 MiB: Larger than the largest WH TLB window; this forces chunking
    // and TLB reassignment.
    size_t buf_size = 0x1080000;

    // Keep track of the patterns we wrote to DRAM so we can verify them later.
    std::vector<std::vector<uint8_t>> patterns;

    // First, write a different pattern to each of the DRAM cores.
    for (auto core : dram_cores) {
        std::vector<uint8_t> pattern(buf_size);
        test_utils::fill_with_random_bytes(pattern.data(), pattern.size());

        cluster.dma_write_to_device(pattern.data(), pattern.size(), chip, core, 0x0);

        patterns.push_back(pattern);
    }

    // Now, read back the patterns we wrote to DRAM and verify them.
    for (size_t i = 0; i < dram_cores.size(); ++i) {
        auto core = dram_cores[i];
        std::vector<uint8_t> readback(buf_size, 0x0);

        read_data_based_on_architecture(cluster, core, readback.data(), 0x0, readback.size());

        EXPECT_EQ(patterns[i], readback) << "Mismatch for core " << core.str() << " addr=0x0"
                                         << " size=" << std::dec << readback.size();
    }
}

/**
 * Test the PCIe DMA controller by using it to write random patterns of random
 * sizes to address 0x0 in a single DRAM core, then reading them back and
 * verifying.  Sizes are constrained to be between 4 bytes and 32 MiB, and are
 * aligned to 4 bytes.  Also tested is the case where the write is done using
 * MMIO instead of DMA.
 */
TEST(TestDeviceIO, DMA2) {
    constexpr ChipId chip = 0;
    std::unique_ptr<Cluster> cluster_ptr = test_utils::make_default_test_cluster();
    Cluster& cluster = *cluster_ptr;

    auto& soc_descriptor = cluster.get_soc_descriptor(chip);
    size_t dram_count = 1;
    std::vector<CoreCoord> dram_cores;
    dram_cores.reserve(dram_count);
    for (size_t i = 0; i < dram_count; ++i) {
        dram_cores.push_back(soc_descriptor.get_dram_core_for_channel(static_cast<int>(i), 0, CoordSystem::NOC0));
    }

    // Constraints for random size generation.
    constexpr size_t MIN_BUF_SIZE = 4;
    constexpr size_t MAX_BUF_SIZE = 0x2000000;

    // Setup random number generation.
    std::random_device rd;
    std::mt19937 rng(rd());
    std::uniform_int_distribution<size_t> size_dist(MIN_BUF_SIZE, MAX_BUF_SIZE);

    // Structure to keep track of the operations.
    struct DmaOpInfo {
        CoreCoord core;
        uint64_t address;
        std::vector<uint8_t> data;  // Store the actual data written for verification.
    };

    constexpr size_t ITERATIONS = 25;
    for (size_t i = 0; i < ITERATIONS; ++i) {
        std::vector<DmaOpInfo> write_ops;
        write_ops.reserve(dram_cores.size());

        // First, write a different random pattern to a random address on each DRAM core.
        for (const auto& core : dram_cores) {
            // Generate random size and address.
            size_t size = size_dist(rng) & ~0x3ULL;
            uint64_t addr = 0;

            // Generate a random pattern of the specified size.
            std::vector<uint8_t> pattern(size);
            test_utils::fill_with_random_bytes(pattern.data(), pattern.size());

            // Perform the DMA write.
            cluster.dma_write_to_device(pattern.data(), pattern.size(), chip, core, addr);

            // Store the operation details for verification.
            write_ops.push_back({core, addr, pattern});
        }

        // Now, read back the patterns we wrote to DRAM and verify them.
        for (const auto& op : write_ops) {
            std::vector<uint8_t> readback(op.data.size());

            read_data_based_on_architecture(cluster, op.core, readback.data(), op.address, readback.size());

            // Verify the data.
            EXPECT_EQ(op.data, readback) << "Mismatch for core " << op.core.str() << " addr=0x" << std::hex
                                         << op.address << " size=" << std::dec << op.data.size();
        }
    }

    // Do it again but use MMIO writes to the DRAM cores instead of DMA.
    // DMA is still used for readback.  The inverse of this test (DMA for write;
    // MMIO for read) is omitted because of how slow MMIO reads are.
    for (size_t i = 0; i < ITERATIONS; ++i) {
        std::vector<DmaOpInfo> write_ops;
        write_ops.reserve(dram_cores.size());

        // First, write a different random pattern to a random address on each DRAM core.
        for (const auto& dram_core : dram_cores) {
            // Generate random size and address.
            size_t size = size_dist(rng) & ~0x3ULL;
            uint64_t addr = 0;

            // Generate a random pattern of the specified size.
            std::vector<uint8_t> pattern(size);
            test_utils::fill_with_random_bytes(pattern.data(), pattern.size());

            // Perform the DMA write.
            cluster.write_to_device(pattern.data(), pattern.size(), chip, dram_core, addr);

            // Store the operation details for verification.
            write_ops.push_back({dram_core, addr, pattern});
        }

        // Add a membar on all dram_cores to ensure the write is completed before reading back.
        // But before that we must set a dram membar which is not conflicting with the write and read we're doing.
        // The DRAM buffer written will always start at 0x0, and we can set barrier after the maximum buffer size.
        auto default_l1_address_params =
            cluster.get_tt_device(chip)->get_architecture_implementation()->get_l1_address_params();
        cluster.set_barrier_address_params(
            {default_l1_address_params.tensix_l1_barrier_base,
             default_l1_address_params.eth_l1_barrier_base,
             MAX_BUF_SIZE});
        cluster.dram_membar(chip);

        // Now, read back the patterns we wrote to DRAM and verify them.
        for (const auto& op : write_ops) {
            std::vector<uint8_t> readback(op.data.size());

            read_data_based_on_architecture(cluster, op.core, readback.data(), op.address, readback.size());

            // Verify the data.
            EXPECT_EQ(op.data, readback) << "Mismatch for core " << op.core.str() << " addr=0x" << std::hex
                                         << op.address << " size=" << std::dec << op.data.size();
        }
    }
}

// Tests that dram_membar can be called with a non-zero subchannel on each chip.
// Uses a mock cluster so no real hardware is required.
TEST(TestDramMembar, DramMembarSubchannelByChannels) {
    Cluster cluster(ClusterOptions{.chip_type = ChipType::MOCK, .target_devices = {0}});

    for (ChipId chip_id : cluster.get_target_device_ids()) {
        const SocDescriptor& soc_desc = cluster.get_soc_descriptor(chip_id);
        const int num_channels = soc_desc.get_num_dram_channels();

        if (num_channels == 0) {
            continue;
        }

        std::unordered_set<uint32_t> all_channels;
        for (int i = 0; i < num_channels; i++) {
            all_channels.insert(i);
        }

        for (int subchannel = 0; subchannel < static_cast<int>(soc_desc.get_dram_cores()[0].size()); subchannel++) {
            EXPECT_NO_THROW(cluster.dram_membar(chip_id, all_channels, subchannel));
        }
    }
}

// Tests that start_device with dram_membar_subchannel propagates to initialize_membars.
// Uses a mock cluster so no real hardware is required.
TEST(TestDramMembar, StartDeviceDramMembarSubchannel) {
    Cluster cluster(ClusterOptions{.chip_type = ChipType::MOCK, .target_devices = {0}});

    // start_device is a no-op for mock chips, but this verifies the API compiles and is callable.
    EXPECT_NO_THROW(cluster.start_device({.init_device = true, .dram_membar_subchannel = 1}));
}

// Stress-size loopback: write/read increasing power-of-two payloads on a Tensix core
// (up to 1 MB) and a DRAM core (up to 256 MB).
TEST_F(TestDeviceIOFixture, DISABLED_LoopbackStressSize) {
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    const uint32_t seed = std::random_device{}();
    GTEST_LOG_(INFO) << "LoopbackStressSize RNG seed = " << seed;
    std::mt19937 gen(seed);
    std::uniform_int_distribution<uint32_t> dis(0, std::numeric_limits<uint32_t>::max());

    auto run_sweep = [&](ChipId chip_id, const CoreCoord& core, uint64_t addr, uint32_t max_shift) {
        for (uint32_t shift = 2; shift <= max_shift; ++shift) {
            const size_t size_bytes = size_t{1} << shift;
            std::vector<uint32_t> wdata(size_bytes / sizeof(uint32_t));
            for (auto& v : wdata) {
                v = dis(gen);
            }
            std::vector<uint32_t> rdata(wdata.size(), 0);

            cluster->write_to_device(wdata.data(), wdata.size() * sizeof(uint32_t), chip_id, core, addr);
            cluster->wait_for_non_mmio_flush(chip_id);
            cluster->read_from_device(rdata.data(), chip_id, core, addr, rdata.size() * sizeof(uint32_t));

            ASSERT_EQ(wdata, rdata) << "Mismatch on core " << core.str() << " with size " << size_bytes;
        }
    };

    for (auto chip_id : cluster->get_target_device_ids()) {
        const SocDescriptor& soc_desc = cluster->get_soc_descriptor(chip_id);

        const auto& tensix_cores = soc_desc.get_cores(CoreType::TENSIX);
        ASSERT_FALSE(tensix_cores.empty());
        run_sweep(chip_id, tensix_cores[0], SAFE_IO_L1_ADDRESS, 20);  // 2^20 = 1 MB

        const auto& dram_cores = soc_desc.get_cores(CoreType::DRAM);
        ASSERT_FALSE(dram_cores.empty());
        run_sweep(chip_id, dram_cores[0], 0x0, 28);  // 2^28 = 256 MB
    }
}
