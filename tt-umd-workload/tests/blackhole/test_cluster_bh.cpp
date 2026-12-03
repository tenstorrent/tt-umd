// SPDX-FileCopyrightText: © 2023 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_set>
#include <variant>
#include <vector>

#include "tests/test_utils/device_event_test_utils.hpp"
#include "tests/test_utils/device_test_utils.hpp"
#include "tests/test_utils/setup_risc_cores.hpp"
#include "tt-umd-workload/cluster.hpp"
#include "tt-umd-workload/cluster_device_event_listener.hpp"
#include "tt-umd-workload/device_event_source.hpp"
#include "tt-umd/cluster_descriptor.hpp"
#include "tt-umd/device_events/device_event_listener.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/tt_device/firmware/device_firmware.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/blackhole_l1.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/cluster_types.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/utils/kmd_versions.hpp"
#include "tt-umd/utils/semver.hpp"
#include "tt-umd/utils/timeouts.hpp"

using namespace tt::umd;

constexpr std::uint32_t DRAM_BARRIER_BASE = 0;

static void set_barrier_params(Cluster& cluster) {
    // Populate address map and NOC parameters that the driver needs for memory barriers and remote transactions.
    cluster.set_barrier_address_params(
        {tt::umd::blackhole::L1_BARRIER_BASE, tt::umd::blackhole::ERISC_BARRIER_BASE, DRAM_BARRIER_BASE});
}

TEST(ClusterBH, CreateDestroy) {
    // Construction and teardown only. Starting the cluster here would also drag in the tensix RISC
    // setup that makes start_device() safe to call in tests, which is a per-core sweep of every chip
    // and dominates the loop on a Galaxy. Starting a cluster and tearing it down is covered by the
    // tests that actually do device IO.
    for (int i = 0; i < 50; i++) {
        auto cluster_ptr = test_utils::make_default_test_cluster();
        Cluster& cluster = *cluster_ptr;
        set_barrier_params(cluster);
        cluster.close_device();
    }
}

TEST(ClusterBH, UnalignedTLB_RW) {
    auto cluster_ptr = test_utils::make_default_test_cluster(ClusterOptions{.num_host_mem_ch_per_mmio_device = 1});
    Cluster& cluster = *cluster_ptr;
    set_barrier_params(cluster);

    // Do this only for a single chip to speed up the test.
    auto chip_id = *cluster.get_target_mmio_device_ids().begin();
    auto& sdesc = cluster.get_soc_descriptor(chip_id);

    test_utils::safe_test_cluster_start(&cluster);

    std::vector<uint32_t> unaligned_sizes = {3, 14, 21, 255, 362, 430, 1022, 1023, 1025};
    for (const auto& size : unaligned_sizes) {
        std::vector<uint8_t> write_vec(size, 0);
        std::iota(write_vec.begin(), write_vec.end(), static_cast<uint8_t>(size));
        std::vector<uint8_t> readback_vec(size, 0);
        std::uint32_t address = tt::umd::blackhole::NCRISC_FIRMWARE_BASE;
        for (int loop = 0; loop < 50; loop++) {
            for (const CoreCoord& core : sdesc.get_cores(CoreType::TENSIX)) {
                cluster.write_to_device(write_vec.data(), size, chip_id, core, address);
                cluster.wait_for_non_mmio_flush();
                cluster.read_from_device(readback_vec.data(), chip_id, core, address, size);
                ASSERT_EQ(readback_vec, write_vec);
                readback_vec = std::vector<uint8_t>(size, 0);
                cluster.write_to_sysmem(write_vec.data(), size, 0, 0, 0);
                cluster.read_from_sysmem(readback_vec.data(), 0, 0, size, 0);
                ASSERT_EQ(readback_vec, write_vec);
                readback_vec = std::vector<uint8_t>(size, 0);
                cluster.wait_for_non_mmio_flush();
            }
            address += 0x20;
        }
    }
    cluster.close_device();
}

TEST(ClusterBH, DynamicTLB_RW) {
    // Don't use any static TLBs in this test. All writes go through a dynamic TLB that needs to be reconfigured for
    // each transaction
    auto cluster_ptr = test_utils::make_default_test_cluster();
    Cluster& cluster = *cluster_ptr;
    set_barrier_params(cluster);

    auto chip_id = *cluster.get_target_mmio_device_ids().begin();
    auto& sdesc = cluster.get_soc_descriptor(chip_id);

    std::vector<uint32_t> vector_to_write = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
    std::vector<uint32_t> zeros = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    std::vector<uint32_t> readback_vec = {};

    std::uint32_t address = tt::umd::blackhole::NCRISC_FIRMWARE_BASE;
    // Stress-test TLB stability by exercising one chip 100 times at different statically mapped addresses.
    for (int loop = 0; loop < 100; loop++) {
        for (const CoreCoord& core : sdesc.get_cores(CoreType::TENSIX)) {
            cluster.write_to_device(
                vector_to_write.data(), vector_to_write.size() * sizeof(std::uint32_t), chip_id, core, address);
            // Barrier to ensure that all writes over ethernet were commited.
            cluster.wait_for_non_mmio_flush();
            test_utils::read_data_from_device(cluster, readback_vec, chip_id, core, address, 40);
            ASSERT_EQ(vector_to_write, readback_vec)
                << "Vector read back from core " << core.str() << " does not match what was written";
            cluster.wait_for_non_mmio_flush();
            cluster.write_to_device(zeros.data(), zeros.size() * sizeof(std::uint32_t), chip_id, core, address);
            cluster.wait_for_non_mmio_flush();
            readback_vec = {};
        }
        address += 0x20;  // Increment by uint32_t size for each write
    }
    printf("Target Tensix cores completed\n");

    // Target DRAM channel 0.
    std::vector<uint32_t> dram_vector_to_write = {10, 11, 12, 13, 14, 15, 16, 17, 18, 19};
    address = 0x400;
    int NUM_CHANNELS = sdesc.get_num_dram_channels();
    for (int loop = 0; loop < 100; loop++) {
        for (int ch = 0; ch < NUM_CHANNELS; ch++) {
            std::vector<CoreCoord> chan = sdesc.get_dram_cores().at(ch);
            CoreCoord subchan = chan.at(0);
            cluster.write_to_device(
                vector_to_write.data(), vector_to_write.size() * sizeof(std::uint32_t), chip_id, subchan, address);
            cluster.wait_for_non_mmio_flush();  // Barrier to ensure that all writes over ethernet were commited
            test_utils::read_data_from_device(cluster, readback_vec, chip_id, subchan, address, 40);
            ASSERT_EQ(vector_to_write, readback_vec)
                << "Vector read back from core " << subchan.x << "-" << subchan.y << "does not match what was written";
            cluster.wait_for_non_mmio_flush();
            cluster.write_to_device(zeros.data(), zeros.size() * sizeof(std::uint32_t), chip_id, subchan, address);
            cluster.wait_for_non_mmio_flush();
            readback_vec = {};
            address += 0x20;  // Increment by uint32_t size for each write
        }
    }
    printf("Target DRAM completed\n");

    cluster.close_device();
}

// TODO(#2485): Re-enable. Writes and reads are not synchronized so they can land on the device out of order; broke
// after PR #2455.
TEST(ClusterBH, DISABLED_MultiThreadedDevice) {
    // Have 2 threads read and write from a single device concurrently
    // All transactions go through a single Dynamic TLB. We want to make sure this is thread/process safe.
    auto cluster_ptr = test_utils::make_default_test_cluster();
    Cluster& cluster = *cluster_ptr;

    set_barrier_params(cluster);

    std::thread th1 = std::thread([&] {
        std::vector<uint32_t> vector_to_write = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        std::vector<uint32_t> readback_vec = {};
        std::uint32_t address = tt::umd::blackhole::NCRISC_FIRMWARE_BASE;
        for (int loop = 0; loop < 100; loop++) {
            for (const CoreCoord& core : cluster.get_soc_descriptor(0).get_cores(CoreType::TENSIX)) {
                cluster.write_to_device(
                    vector_to_write.data(), vector_to_write.size() * sizeof(std::uint32_t), 0, core, address);
                test_utils::read_data_from_device(cluster, readback_vec, 0, core, address, 40);
                ASSERT_EQ(vector_to_write, readback_vec)
                    << "Vector read back from core " << core.str() << " does not match what was written";
                readback_vec = {};
            }
            address += 0x20;
        }
    });

    std::thread th2 = std::thread([&] {
        std::vector<uint32_t> vector_to_write = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        std::vector<uint32_t> readback_vec = {};
        std::uint32_t address = 0x30000000;
        for (const std::vector<CoreCoord>& core_ls : cluster.get_soc_descriptor(0).get_dram_cores()) {
            for (int loop = 0; loop < 100; loop++) {
                for (const CoreCoord& core : core_ls) {
                    cluster.write_to_device(
                        vector_to_write.data(), vector_to_write.size() * sizeof(std::uint32_t), 0, core, address);
                    test_utils::read_data_from_device(cluster, readback_vec, 0, core, address, 40);
                    ASSERT_EQ(vector_to_write, readback_vec)
                        << "Vector read back from core " << core.str() << " does not match what was written";
                    readback_vec = {};
                }
                address += 0x20;
            }
        }
    });

    th1.join();
    th2.join();
    cluster.close_device();
}

TEST(ClusterBH, MultiThreadedMemBar) {
    // Have 2 threads read and write from a single device concurrently.
    // We want to make sure the memory barrier is thread/process safe.

    // Memory barrier flags get sent to address 0 for all channels in this test.
    uint32_t base_addr = tt::umd::blackhole::DATA_BUFFER_SPACE_BASE;
    auto cluster_ptr = test_utils::make_default_test_cluster();
    Cluster& cluster = *cluster_ptr;
    set_barrier_params(cluster);

    std::vector<uint32_t> readback_membar_vec = {};
    for (const CoreCoord& core : cluster.get_soc_descriptor(0).get_cores(CoreType::TENSIX)) {
        test_utils::read_data_from_device(
            cluster, readback_membar_vec, 0, core, tt::umd::blackhole::L1_BARRIER_BASE, 4);
        ASSERT_EQ(
            readback_membar_vec.at(0), 187);  // Ensure that memory barriers were correctly initialized on all workers
        readback_membar_vec = {};
    }

    for (int chan = 0; chan < cluster.get_soc_descriptor(0).get_num_dram_channels(); chan++) {
        CoreCoord core = cluster.get_soc_descriptor(0).get_dram_core_for_channel(chan, 0, CoordSystem::TRANSLATED);
        test_utils::read_data_from_device(cluster, readback_membar_vec, 0, core, 0, 4);
        ASSERT_EQ(
            readback_membar_vec.at(0), 187);  // Ensure that memory barriers were correctly initialized on all DRAM
        readback_membar_vec = {};
    }

    for (const CoreCoord& core : cluster.get_soc_descriptor(0).get_cores(CoreType::ETH)) {
        test_utils::read_data_from_device(
            cluster, readback_membar_vec, 0, core, tt::umd::blackhole::ERISC_BARRIER_BASE, 4);
        ASSERT_EQ(
            readback_membar_vec.at(0),
            187);  // Ensure that memory barriers were correctly initialized on all ethernet cores
        readback_membar_vec = {};
    }

    // Launch 2 thread accessing different locations of L1 and using memory barrier between write and read
    // Ensure now RAW race and membars are thread safe.
    std::vector<uint32_t> vec1(2560);
    std::vector<uint32_t> vec2(2560);
    std::vector<uint32_t> zeros(2560, 0);

    for (int i = 0; i < vec1.size(); i++) {
        vec1.at(i) = i;
    }
    std::iota(vec2.begin(), vec2.end(), vec1.size());
    std::thread th1 = std::thread([&] {
        std::uint32_t address = base_addr;
        for (int loop = 0; loop < 50; loop++) {
            for (const CoreCoord& core : cluster.get_soc_descriptor(0).get_cores(CoreType::TENSIX)) {
                std::vector<uint32_t> readback_vec = {};
                cluster.write_to_device(vec1.data(), vec1.size() * sizeof(std::uint32_t), 0, core, address);
                cluster.l1_membar(0, {core});
                test_utils::read_data_from_device(cluster, readback_vec, 0, core, address, 4 * vec1.size());
                ASSERT_EQ(readback_vec, vec1);
                cluster.write_to_device(zeros.data(), zeros.size() * sizeof(std::uint32_t), 0, core, address);
                readback_vec = {};
            }
        }
    });

    std::thread th2 = std::thread([&] {
        std::uint64_t address = base_addr + vec1.size() * 4;
        for (int loop = 0; loop < 50; loop++) {
            for (const CoreCoord& core : cluster.get_soc_descriptor(0).get_cores(CoreType::TENSIX)) {
                std::vector<uint32_t> readback_vec = {};
                cluster.write_to_device(vec2.data(), vec2.size() * sizeof(std::uint32_t), 0, core, address);
                cluster.l1_membar(0, {core});
                test_utils::read_data_from_device(cluster, readback_vec, 0, core, address, 4 * vec2.size());
                ASSERT_EQ(readback_vec, vec2);
                cluster.write_to_device(zeros.data(), zeros.size() * sizeof(std::uint32_t), 0, core, address);
                readback_vec = {};
            }
        }
    });

    th1.join();
    th2.join();

    for (const CoreCoord& core : cluster.get_soc_descriptor(0).get_cores(CoreType::TENSIX)) {
        test_utils::read_data_from_device(
            cluster, readback_membar_vec, 0, core, tt::umd::blackhole::L1_BARRIER_BASE, 4);
        ASSERT_EQ(
            readback_membar_vec.at(0), 187);  // Ensure that memory barriers end up in the correct sate for workers
        readback_membar_vec = {};
    }

    for (const CoreCoord& core : cluster.get_soc_descriptor(0).get_cores(CoreType::ETH)) {
        test_utils::read_data_from_device(
            cluster, readback_membar_vec, 0, core, tt::umd::blackhole::ERISC_BARRIER_BASE, 4);
        ASSERT_EQ(
            readback_membar_vec.at(0),
            187);  // Ensure that memory barriers end up in the correct sate for ethernet cores
        readback_membar_vec = {};
    }
    cluster.close_device();
}

// Regression test for the no-double-store property of write_to_device on TLB-mapped
// device memory. Each iteration issues one DWORD write_to_device and checks that the
// NIU posted-write counter advances by exactly one — i.e. that we did not emit two
// PCIe writes for the same address (which is what glibc memcpy's overlapping tail
// stores would do, and which corrupts data on device memory).
//
// Assumes single-writer single-process: nothing else on the host or device is writing
// to this chip while the test runs. Compares the NIU counter delta against a
// host-side counter, so any concurrent writer invalidates the assertion.
TEST(ClusterBH, WriteCountMatchesPostedWrites) {
    // NOC register that counts the number of posted write requests received by a core.
    constexpr uint64_t NIU_SLV_POSTED_WR_REQ_RECEIVED = 0xffb202e0;
    constexpr uint32_t kNumWrites = 100000;

    auto cluster_ptr = test_utils::make_default_test_cluster();
    Cluster& cluster = *cluster_ptr;
    set_barrier_params(cluster);
    test_utils::safe_test_cluster_start(&cluster);

    auto chip_id = *cluster.get_target_mmio_device_ids().begin();
    auto tensix_core = cluster.get_soc_descriptor(chip_id).get_cores(CoreType::TENSIX).at(0);

    uint64_t addr = 0;
    uint32_t data = 1;
    uint32_t counter = 0;

    uint32_t base_reg_val;
    cluster.read_from_device_reg(&base_reg_val, chip_id, tensix_core, NIU_SLV_POSTED_WR_REQ_RECEIVED, sizeof(uint32_t));

    for (uint32_t i = 0; i < kNumWrites; i++) {
        cluster.write_to_device(&data, sizeof(data), chip_id, tensix_core, addr);
        counter++;

        uint32_t reg_val;
        cluster.read_from_device_reg(&reg_val, chip_id, tensix_core, NIU_SLV_POSTED_WR_REQ_RECEIVED, sizeof(uint32_t));

        uint32_t diff = reg_val - base_reg_val;

        ASSERT_EQ(counter, diff);

        uint32_t data_check = 0;
        cluster.read_from_device(&data_check, chip_id, tensix_core, addr, sizeof(data));

        EXPECT_EQ(static_cast<uint32_t>(data_check), static_cast<uint32_t>(data));

        data++;
    }
    cluster.close_device();
}

// Verifies that all ETH channels are classified as either active/idle.
TEST(ClusterBH, TotalNumberOfEthCores) {
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    const size_t num_eth_cores = cluster->get_soc_descriptor(0).get_cores(CoreType::ETH).size();

    ClusterDescriptor* cluster_desc = cluster->get_cluster_description();
    const size_t num_active_channels = cluster_desc->get_active_eth_channels(0).size();
    const size_t num_idle_channels = cluster_desc->get_idle_eth_channels(0).size();

    EXPECT_EQ(num_eth_cores, num_active_channels + num_idle_channels);
}

TEST(ClusterBH, PCIECores) {
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    for (ChipId chip : cluster->get_target_device_ids()) {
        const auto& pcie_cores = cluster->get_soc_descriptor(chip).get_cores(CoreType::PCIE);

        EXPECT_EQ(pcie_cores.size(), 1);

        const auto& harvested_pcie_cores = cluster->get_soc_descriptor(chip).get_harvested_cores(CoreType::PCIE);

        EXPECT_EQ(harvested_pcie_cores.size(), 1);

        EXPECT_NE(pcie_cores.at(0).x, harvested_pcie_cores.at(0).x);
    }
}

TEST(ClusterBH, L2CPUCores) {
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    for (ChipId chip : cluster->get_target_device_ids()) {
        const auto& l2cpu_cores = cluster->get_soc_descriptor(chip).get_cores(CoreType::L2CPU);
        const auto& harvested_l2cpu_cores = cluster->get_soc_descriptor(chip).get_harvested_cores(CoreType::L2CPU);

        EXPECT_LE(harvested_l2cpu_cores.size(), 2);
        EXPECT_EQ(l2cpu_cores.size() + harvested_l2cpu_cores.size(), 4);
    }
}

// Unlike WH, which can support both untranslated and translated coordinate spaces, on BH these spaces are overlapping.
TEST(ClusterBH, VirtualCoordinateBroadcast) {
    // Broadcast multiple vectors to tensix and dram grid. Verify broadcasted data is read back correctly, and that
    // a broadcast targeting one core type does not leak writes to the other.
    // Blackhole has no ERISC firmware broadcast, so this exercises the SW fallback in broadcast_write_to_cluster.
    auto cluster_ptr = test_utils::make_default_test_cluster(ClusterOptions{.num_host_mem_ch_per_mmio_device = 1});
    Cluster& cluster = *cluster_ptr;
    set_barrier_params(cluster);
    auto mmio_devices = cluster.get_target_mmio_device_ids();

    test_utils::safe_test_cluster_start(&cluster);

    std::vector<uint32_t> broadcast_sizes = {1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384};
    uint32_t address = tt::umd::blackhole::DATA_BUFFER_SPACE_BASE;
    // For BH the broadcast falls back to a per-chip SW loop. Exclude DRAM translated cols (17, 18) plus a couple of
    // tensix rows/cols (translated cols 1..7, 10..16; rows 2..11) for selective filtering.
    std::set<size_t> rows_to_exclude = {4, 6};
    std::set<size_t> cols_to_exclude = {3, 11, 17, 18};
    // Exclude all tensix translated columns (1..7, 10..16) so only DRAM (translated cols 17..18) receives the
    // broadcast.
    std::set<size_t> rows_to_exclude_for_dram_broadcast = {24, 25};  // Exclude ETH and PCIE rows for the DRAM broadcast
    std::set<size_t> cols_to_exclude_for_dram_broadcast = {1, 2, 3, 4, 5, 6, 7, 10, 11, 12, 13, 14, 15, 16};

    // Read back only a sample of each chip's broadcast target grid. The same set is pre-zeroed,
    // verified, and re-zeroed every iteration, so the "not written by the other broadcast" checks
    // always run against cores with a known baseline.
    std::map<ChipId, std::vector<CoreCoord>> tensix_cores_to_check;
    for (auto chip_id : cluster.get_target_device_ids()) {
        tensix_cores_to_check[chip_id] = test_utils::broadcast_readback_cores(
            cluster.get_soc_descriptor(chip_id), rows_to_exclude, cols_to_exclude, CoordSystem::TRANSLATED);
    }

    // Pre-zero tensix L1 and DRAM at the test address so the "not written" assertions have a known baseline.
    std::vector<uint32_t> initial_zeros(broadcast_sizes.back(), 0);
    for (auto chip_id : cluster.get_target_device_ids()) {
        for (const CoreCoord& core : tensix_cores_to_check.at(chip_id)) {
            cluster.write_to_device(
                initial_zeros.data(), initial_zeros.size() * sizeof(std::uint32_t), chip_id, core, address);
        }
        for (int chan = 0; chan < cluster.get_soc_descriptor(chip_id).get_num_dram_channels(); chan++) {
            const CoreCoord core =
                cluster.get_soc_descriptor(chip_id).get_dram_core_for_channel(chan, 0, CoordSystem::TRANSLATED);
            cluster.write_to_device(
                initial_zeros.data(), initial_zeros.size() * sizeof(std::uint32_t), chip_id, core, address);
        }
    }
    cluster.wait_for_non_mmio_flush();

    for (const auto& size : broadcast_sizes) {
        std::vector<uint32_t> vector_to_write(size);
        std::vector<uint32_t> zeros(size);
        std::vector<uint32_t> readback_vec = {};
        for (int i = 0; i < size; i++) {
            vector_to_write[i] = i;
            zeros[i] = 0;
        }
        // Broadcast to Tensix.
        cluster.broadcast_write_to_cluster(
            vector_to_write.data(), vector_to_write.size() * 4, address, {}, rows_to_exclude, cols_to_exclude, true);
        cluster.wait_for_non_mmio_flush();

        for (auto chip_id : cluster.get_target_device_ids()) {
            // Tensix cores received the broadcast; zero them out.
            for (const CoreCoord& core : tensix_cores_to_check.at(chip_id)) {
                test_utils::read_data_from_device(
                    cluster, readback_vec, chip_id, core, address, vector_to_write.size() * 4);
                ASSERT_EQ(vector_to_write, readback_vec)
                    << "Vector read back from chip " << chip_id << " core " << core.str()
                    << " does not match what was broadcasted for size " << size;
                cluster.write_to_device(zeros.data(), zeros.size() * sizeof(std::uint32_t), chip_id, core, address);
                readback_vec = {};
            }
            // DRAM cores must NOT have been written by the tensix broadcast.
            for (int chan = 0; chan < cluster.get_soc_descriptor(chip_id).get_num_dram_channels(); chan++) {
                const CoreCoord core =
                    cluster.get_soc_descriptor(chip_id).get_dram_core_for_channel(chan, 0, CoordSystem::TRANSLATED);
                test_utils::read_data_from_device(
                    cluster, readback_vec, chip_id, core, address, vector_to_write.size() * 4);
                ASSERT_EQ(zeros, readback_vec) << "DRAM core " << chip_id << " " << core.str()
                                               << " was modified by tensix broadcast for size " << size;
                readback_vec = {};
            }
        }
        cluster.wait_for_non_mmio_flush();

        // Broadcast to DRAM.
        cluster.broadcast_write_to_cluster(
            vector_to_write.data(),
            vector_to_write.size() * 4,
            address,
            {},
            rows_to_exclude_for_dram_broadcast,
            cols_to_exclude_for_dram_broadcast,
            true);
        cluster.wait_for_non_mmio_flush();

        for (auto chip_id : cluster.get_target_device_ids()) {
            // DRAM cores received the broadcast.
            for (int chan = 0; chan < cluster.get_soc_descriptor(chip_id).get_num_dram_channels(); chan++) {
                const CoreCoord core =
                    cluster.get_soc_descriptor(chip_id).get_dram_core_for_channel(chan, 0, CoordSystem::TRANSLATED);
                test_utils::read_data_from_device(
                    cluster, readback_vec, chip_id, core, address, vector_to_write.size() * 4);
                ASSERT_EQ(vector_to_write, readback_vec)
                    << "Vector read back from DRAM core " << chip_id << " " << core.str()
                    << " does not match what was broadcasted for size " << size;
                readback_vec = {};
            }
            // Tensix cores must NOT have been written by the DRAM broadcast.
            for (const CoreCoord& core : tensix_cores_to_check.at(chip_id)) {
                test_utils::read_data_from_device(
                    cluster, readback_vec, chip_id, core, address, vector_to_write.size() * 4);
                ASSERT_EQ(zeros, readback_vec) << "Tensix core " << chip_id << " " << core.str()
                                               << " was modified by DRAM broadcast for size " << size;
                readback_vec = {};
            }
            // Zero DRAM so the next iteration starts clean.
            for (int chan = 0; chan < cluster.get_soc_descriptor(chip_id).get_num_dram_channels(); chan++) {
                const CoreCoord core =
                    cluster.get_soc_descriptor(chip_id).get_dram_core_for_channel(chan, 0, CoordSystem::TRANSLATED);
                cluster.write_to_device(zeros.data(), zeros.size() * sizeof(std::uint32_t), chip_id, core, address);
            }
        }
        cluster.wait_for_non_mmio_flush();
    }
    cluster.close_device();
}

namespace {

// Publishes a TEST record, with data[2] set to data2 and the given source, through the chip's firmware.
void publish_cluster_test_event(TTDevice& tt_device, uint32_t data2, uint16_t source = 0) {
    constexpr uint32_t repeat = 1;
    DeviceCommandResult result = tt_device.get_device_firmware()->send_device_command(
        test_utils::TEST_EVENT_RECORD_MSG,
        test_utils::test_event_record_args(source, repeat, 0, 0, 0, data2),
        timeout::FIRMWARE_MESSAGE_TIMEOUT);
    ASSERT_EQ(result.exit_code, 0u);
}

}  // namespace

TEST(ClusterBH, EventListenerReportsRecordsUnderChipId) {
    if (!PCIDevice::is_device_events_supported()) {
        GTEST_SKIP() << "KMD " << PCIDevice::read_kmd_version().str() << " is below required " << KMD_READ_EVENTS.str();
    }

    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();
    const std::set<ChipId> local_chip_ids = cluster->get_target_mmio_device_ids();
    if (local_chip_ids.empty()) {
        GTEST_SKIP() << "No Tenstorrent devices found.";
    }

    std::set<ChipId> uncovered_chip_ids;
    std::unique_ptr<ClusterDeviceEventListener> listener = cluster->create_event_listener(&uncovered_chip_ids);
    for (const ChipId chip_id : local_chip_ids) {
        EXPECT_EQ(uncovered_chip_ids.count(chip_id), 0u) << "Local chip " << chip_id << " is not covered";
    }

    // The last chip, so that on a multi-chip system the chip ID isn't 0 by coincidence.
    const ChipId chip_id = *local_chip_ids.rbegin();
    TTDevice* tt_device = cluster->get_tt_device(chip_id);
    if (!tt_device->create_event_reader()->is_firmware_attached()) {
        GTEST_SKIP() << "Firmware does not publish device events.";
    }

    tt_device->set_power_state(PowerState::HIGH);
    // Kind 0x1 marks a tile source; translated Tensix (1, 2) exists on every Blackhole.
    publish_cluster_test_event(*tt_device, 17, 0x1081);
    std::vector<ChipEventBatch> batches = listener->read_for(4, test_utils::EVENT_READ_TIMEOUT);
    tt_device->set_power_state(PowerState::LOW);

    ASSERT_EQ(batches.size(), 1u);
    EXPECT_EQ(batches[0].chip_id, chip_id);
    ASSERT_EQ(batches[0].batch.events.size(), 1u);
    EXPECT_EQ(batches[0].batch.events[0].data[2], 17u);
    ASSERT_EQ(batches[0].sources.size(), 1u);
    const auto* tile = std::get_if<EventSourceTile>(&batches[0].sources.front());
    ASSERT_NE(tile, nullptr);
    EXPECT_EQ(tile->core, CoreCoord(1, 2, CoreType::TENSIX, CoordSystem::TRANSLATED));
}

TEST(ClusterBH, EventListenerReportsFirmwareAttachedUnderChipId) {
    if (!PCIDevice::is_device_events_supported()) {
        GTEST_SKIP() << "KMD " << PCIDevice::read_kmd_version().str() << " is below required " << KMD_READ_EVENTS.str();
    }

    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();
    const std::set<ChipId> local_chip_ids = cluster->get_target_mmio_device_ids();
    if (local_chip_ids.empty()) {
        GTEST_SKIP() << "No Tenstorrent devices found.";
    }

    // The last chip, so that on a multi-chip system the chip ID isn't 0 by coincidence.
    const ChipId chip_id = *local_chip_ids.rbegin();
    if (!cluster->get_tt_device(chip_id)->create_event_reader()->is_firmware_attached()) {
        GTEST_SKIP() << "Firmware does not publish device events.";
    }

    std::unique_ptr<ClusterDeviceEventListener> listener = cluster->create_event_listener(std::set<ChipId>{chip_id});
    EXPECT_TRUE(listener->is_firmware_attached(chip_id));
}

TEST(ClusterBH, EventListenerForChipSubsetLeavesOtherChipsOut) {
    if (!PCIDevice::is_device_events_supported()) {
        GTEST_SKIP() << "KMD " << PCIDevice::read_kmd_version().str() << " is below required " << KMD_READ_EVENTS.str();
    }

    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();
    const std::set<ChipId> local_chip_ids = cluster->get_target_mmio_device_ids();
    if (local_chip_ids.size() < 2) {
        GTEST_SKIP() << "Needs two Tenstorrent devices.";
    }

    const ChipId listened_chip_id = *local_chip_ids.begin();
    const ChipId other_chip_id = *local_chip_ids.rbegin();
    TTDevice* listened_tt_device = cluster->get_tt_device(listened_chip_id);
    TTDevice* other_tt_device = cluster->get_tt_device(other_chip_id);
    if (!listened_tt_device->create_event_reader()->is_firmware_attached() ||
        !other_tt_device->create_event_reader()->is_firmware_attached()) {
        GTEST_SKIP() << "Firmware does not publish device events.";
    }

    std::set<ChipId> uncovered_chip_ids;
    std::unique_ptr<ClusterDeviceEventListener> listener =
        cluster->create_event_listener(std::set<ChipId>{listened_chip_id}, &uncovered_chip_ids);
    EXPECT_TRUE(uncovered_chip_ids.empty());

    // The other chip's record is published first, so it would arrive no later than the listened chip's.
    listened_tt_device->set_power_state(PowerState::HIGH);
    other_tt_device->set_power_state(PowerState::HIGH);
    publish_cluster_test_event(*other_tt_device, 23);
    publish_cluster_test_event(*listened_tt_device, 29);
    std::vector<ChipEventBatch> batches = listener->read_for(4, test_utils::EVENT_READ_TIMEOUT);
    std::vector<ChipEventBatch> later_batches = listener->read_for(4, std::chrono::milliseconds(200));
    other_tt_device->set_power_state(PowerState::LOW);
    listened_tt_device->set_power_state(PowerState::LOW);

    ASSERT_EQ(batches.size(), 1u);
    EXPECT_EQ(batches[0].chip_id, listened_chip_id);
    ASSERT_EQ(batches[0].batch.events.size(), 1u);
    EXPECT_EQ(batches[0].batch.events[0].data[2], 29u);
    EXPECT_TRUE(later_batches.empty());
}

TEST(ClusterBH, EventListenerReadsAfterItsClusterIsDestroyed) {
    if (!PCIDevice::is_device_events_supported()) {
        GTEST_SKIP() << "KMD " << PCIDevice::read_kmd_version().str() << " is below required " << KMD_READ_EVENTS.str();
    }

    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();
    const std::set<ChipId> local_chip_ids = cluster->get_target_mmio_device_ids();
    if (local_chip_ids.empty()) {
        GTEST_SKIP() << "No Tenstorrent devices found.";
    }

    const ChipId chip_id = *local_chip_ids.rbegin();
    TTDevice* cluster_tt_device = cluster->get_tt_device(chip_id);
    if (!cluster_tt_device->create_event_reader()->is_firmware_attached()) {
        GTEST_SKIP() << "Firmware does not publish device events.";
    }
    const int pci_device_num = cluster->get_cluster_description()->get_chips_with_mmio().at(chip_id);

    std::unique_ptr<ClusterDeviceEventListener> listener = cluster->create_event_listener();

    // Destroys the Cluster's TTDevices, which the listener keeps no reference to.
    cluster.reset();

    std::unique_ptr<TTDevice> tt_device = TTDevice::create(pci_device_num);
    tt_device->set_power_state(PowerState::HIGH);
    tt_device->get_device_firmware()->init_firmware(timeout::FIRMWARE_STARTUP_TIMEOUT);
    publish_cluster_test_event(*tt_device, 19);
    std::vector<ChipEventBatch> batches = listener->read_for(4, test_utils::EVENT_READ_TIMEOUT);
    tt_device->set_power_state(PowerState::LOW);

    ASSERT_EQ(batches.size(), 1u);
    EXPECT_EQ(batches[0].chip_id, chip_id);
    ASSERT_EQ(batches[0].batch.events.size(), 1u);
    EXPECT_EQ(batches[0].batch.events[0].data[2], 19u);
}
