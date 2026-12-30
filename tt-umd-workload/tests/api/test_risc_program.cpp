// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// This file holds RISC processor specific API tests for brisc, ncrisc, and other RISC cores.

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iterator>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <unordered_set>
#include <vector>

#include "test_utils/assembly_programs_for_tests.hpp"
#include "test_utils/setup_risc_cores.hpp"
#include "tests/test_utils/device_test_utils.hpp"
#include "tests/test_utils/test_api_common.hpp"
#include "tt-umd-utils/internal/polling.hpp"
#include "tt-umd-workload/cluster.hpp"
#include "tt-umd/arch/architecture_implementation.hpp"
#include "tt-umd/cluster_descriptor.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/risc_type.hpp"

using namespace tt::umd;

namespace {

// A released RISC runs asynchronously to the host, so its effects are polled for rather than read once.
constexpr auto RISC_PROGRESS_TIMEOUT = std::chrono::seconds(10);

// Reads the word at address until done(value) holds or the timeout expires. The read is part of every check because
// in-process TTSim advances its clock on NOC reads, not with wall time.
bool poll_word_until(
    Cluster& cluster,
    ChipId chip_id,
    const CoreCoord& core,
    uint64_t address,
    const std::function<bool(uint32_t)>& done) {
    return utils::poll_until(
        [&]() {
            uint32_t value = 0;
            cluster.read_from_device(&value, chip_id, core, address, sizeof(value));
            return done(value);
        },
        RISC_PROGRESS_TIMEOUT,
        /*busy_poll_window=*/std::chrono::milliseconds(1),
        /*poll_interval=*/std::chrono::microseconds(100));
}

bool wait_for_value(Cluster& cluster, ChipId chip_id, const CoreCoord& core, uint64_t address, uint32_t expected) {
    return poll_word_until(cluster, chip_id, core, address, [expected](uint32_t value) { return value == expected; });
}

bool counter_advances(Cluster& cluster, ChipId chip_id, const CoreCoord& core, uint64_t counter_address) {
    uint32_t first_value = 0;
    cluster.read_from_device(&first_value, chip_id, core, counter_address, sizeof(first_value));
    return poll_word_until(
        cluster, chip_id, core, counter_address, [first_value](uint32_t value) { return value != first_value; });
}

bool has_tensix_brisc(Cluster& cluster) {
    const tt::ARCH arch = cluster.get_tt_device(0)->get_arch();
    return arch == tt::ARCH::WORMHOLE_B0 || arch == tt::ARCH::BLACKHOLE;
}

}  // namespace

// This test uses the machine instructions from the header file assembly_programs_for_tests.hpp. How to generate
// this program is explained in the GENERATE_ASSEMBLY_FOR_TESTS.md file.
TEST(TestRiscProgram, DeassertResetBrisc) {
    // The test has large transfers to remote chip, so system memory significantly speeds up the test.
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster(ClusterOptions{}, /*needs_sysmem=*/true);
    if (!has_tensix_brisc(*cluster)) {
        GTEST_SKIP() << "The BRISC programs are Wormhole and Blackhole machine code.";
    }

    constexpr uint32_t a_variable_value = 0x87654000;
    constexpr uint64_t a_variable_address = 0x10000;
    constexpr uint64_t brisc_code_address = 0x20;

    auto tensix_l1_size = cluster->get_soc_descriptor(0).get_worker_l1_size();

    std::vector<uint8_t> zero_data(tensix_l1_size, 0);

    auto chip_ids = cluster->get_target_device_ids();
    for (auto& chip_id : chip_ids) {
        auto tensix_cores = cluster->get_soc_descriptor(chip_id).get_cores(CoreType::TENSIX);

        for (const CoreCoord& tensix_core : tensix_cores) {
            RiscType select_all_tensix_riscv_cores{RiscType::ALL_TENSIX};

            cluster->assert_risc_reset(chip_id, tensix_core, select_all_tensix_riscv_cores);

            cluster->l1_membar(chip_id, {tensix_core});

            // Zero out L1.
            cluster->write_to_device(zero_data.data(), zero_data.size(), chip_id, tensix_core, 0);

            cluster->l1_membar(chip_id, {tensix_core});

            cluster->write_to_device(&BRISC_TRAMPOLINE_JMP, sizeof(BRISC_TRAMPOLINE_JMP), chip_id, tensix_core, 0);
            cluster->write_to_device(
                simple_brisc_program.data(),
                simple_brisc_program.size() * sizeof(uint32_t),
                chip_id,
                tensix_core,
                brisc_code_address);

            cluster->l1_membar(chip_id, {tensix_core});

            cluster->deassert_risc_reset(chip_id, tensix_core, RiscType::BRISC);

            cluster->l1_membar(chip_id, {tensix_core});

            EXPECT_TRUE(wait_for_value(*cluster, chip_id, tensix_core, a_variable_address, a_variable_value))
                << "chip_id: " << chip_id << ", x: " << tensix_core.x << ", y: " << tensix_core.y << "\n";
        }
    }
}

TEST(TestRiscProgram, DeassertResetWithCounterBrisc) {
    // The test has large transfers to remote chip, so system memory significantly speeds up the test.
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster(ClusterOptions{}, /*needs_sysmem=*/true);
    if (!has_tensix_brisc(*cluster)) {
        GTEST_SKIP() << "The BRISC programs are Wormhole and Blackhole machine code.";
    }

    // TODO: remove this check when it is figured out what is happening with Blackhole version of this test.
    if (cluster->get_tt_device(0)->get_arch() == tt::ARCH::BLACKHOLE) {
        GTEST_SKIP() << "Skipping test for Blackhole architecture, as it seems flaky for Blackhole.";
    }

    auto tensix_l1_size = cluster->get_soc_descriptor(0).get_worker_l1_size();
    std::vector<uint32_t> zero_data(tensix_l1_size / sizeof(uint32_t), 0);

    constexpr uint64_t counter_address = 0x10000;
    constexpr uint64_t brisc_code_address = 0x20;

    uint32_t first_readback_value = 0;
    uint32_t second_readback_value = 0;

    auto chip_ids = cluster->get_target_device_ids();
    for (auto& chip_id : chip_ids) {
        auto tensix_cores = cluster->get_soc_descriptor(chip_id).get_cores(CoreType::TENSIX);

        for (const CoreCoord& tensix_core : tensix_cores) {
            cluster->write_to_device(zero_data.data(), zero_data.size() * sizeof(uint32_t), chip_id, tensix_core, 0x0);

            cluster->l1_membar(chip_id, {tensix_core});

            RiscType select_all_tensix_riscv_cores{RiscType::ALL_TENSIX};

            cluster->assert_risc_reset(chip_id, tensix_core, select_all_tensix_riscv_cores);

            cluster->write_to_device(&BRISC_TRAMPOLINE_JMP, sizeof(BRISC_TRAMPOLINE_JMP), chip_id, tensix_core, 0);
            cluster->write_to_device(
                counter_brisc_program.data(),
                counter_brisc_program.size() * sizeof(uint32_t),
                chip_id,
                tensix_core,
                brisc_code_address);

            cluster->l1_membar(chip_id, {tensix_core});

            cluster->deassert_risc_reset(chip_id, tensix_core, RiscType::BRISC);

            // A running BRISC keeps incrementing the counter in L1.
            EXPECT_TRUE(counter_advances(*cluster, chip_id, tensix_core, counter_address));

            cluster->l1_membar(chip_id, {tensix_core});

            cluster->assert_risc_reset(chip_id, tensix_core, RiscType::BRISC);

            cluster->read_from_device(
                &first_readback_value, chip_id, tensix_core, counter_address, sizeof(first_readback_value));

            cluster->read_from_device(
                &second_readback_value, chip_id, tensix_core, counter_address, sizeof(second_readback_value));

            // When the BRISC is in reset state the counter is not incremented in L1, and we expect values to be
            // different on two reads from device
            EXPECT_EQ(second_readback_value, first_readback_value);
        }
    }
}

TEST_P(ClusterAssertDeassertRiscsTest, TriscNcriscAssertDeassertTest) {
    // The test has large transfers to remote chip, so system memory significantly speeds up the test.
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster(ClusterOptions{}, /*needs_sysmem=*/true);

    // TODO: remove this check when it is figured out what is happening with Blackhole version of this test.
    if (cluster->get_tt_device(0)->get_arch() == tt::ARCH::BLACKHOLE) {
        GTEST_SKIP() << "Skipping test for Blackhole architecture, as it seems flaky for Blackhole.";
    }

    // TODO: remove this check when it is figured out what is happening with llmbox.
    if (cluster->get_tt_device(0)->get_arch() == tt::ARCH::WORMHOLE_B0 &&
        cluster->get_target_device_ids().size() == 8) {
        GTEST_SKIP() << "Skipping test for LLMBox architecture, as it seems flaky.";
    }

    auto get_brisc_configuration_program_for_chip = [](Cluster* cluster,
                                                       ChipId chip_id) -> std::optional<std::array<uint32_t, 17>> {
        switch (cluster->get_cluster_description()->get_arch(chip_id)) {
            case tt::ARCH::WORMHOLE_B0:
                return std::make_optional(wh_brisc_configuration_program);
            case tt::ARCH::BLACKHOLE:
                return std::make_optional(bh_brisc_configuration_program);
            default:
                return std::nullopt;
        }
    };

    const auto& configurations_of_risc_cores = GetParam().riscs;

    constexpr uint64_t brisc_code_address = 0x20;

    uint32_t first_readback_value = 0;
    uint32_t second_readback_value = 0;

    auto tensix_l1_size = cluster->get_soc_descriptor(0).get_worker_l1_size();
    std::vector<uint32_t> zero_data(tensix_l1_size / sizeof(uint32_t), 0);

    // Every parameter runs the same sequence over the same core grid, differing only in which RISCs it
    // brings up, so running each of them on every chip is redundant work that grows with cluster size.
    // Give each parameter one chip instead: on a cluster with at least as many chips as parameters each
    // one lands on a different chip. All-chip coverage of assert/deassert stays with
    // TestRiscProgram.DeassertResetBrisc, which still sweeps every chip and core.
    const auto cluster_chip_ids = cluster->get_target_device_ids();
    const std::vector<ChipId> chip_ids = {
        *std::next(cluster_chip_ids.begin(), GetParam().index % cluster_chip_ids.size())};

    for (auto& chip_id : chip_ids) {
        auto brisc_configuration_program = get_brisc_configuration_program_for_chip(cluster.get(), chip_id);

        if (!brisc_configuration_program) {
            GTEST_SKIP() << "Unsupported architecture for deassert test.";
        }

        auto tensix_cores = cluster->get_soc_descriptor(chip_id).get_cores(CoreType::TENSIX);

        RiscType risc_cores{RiscType::NONE};

        for (const CoreCoord& tensix_core : tensix_cores) {
            cluster->assert_risc_reset(chip_id, tensix_core, RiscType::ALL_TENSIX);

            cluster->l1_membar(chip_id, {tensix_core});

            cluster->write_to_device(zero_data.data(), zero_data.size() * sizeof(uint32_t), chip_id, tensix_core, 0x0);

            cluster->l1_membar(chip_id, {tensix_core});

            cluster->write_to_device(&BRISC_TRAMPOLINE_JMP, sizeof(BRISC_TRAMPOLINE_JMP), chip_id, tensix_core, 0);
            cluster->write_to_device(
                brisc_configuration_program.value().data(),
                brisc_configuration_program.value().size() * sizeof(uint32_t),
                chip_id,
                tensix_core,
                brisc_code_address);

            cluster->l1_membar(chip_id, {tensix_core});

            cluster->deassert_risc_reset(chip_id, tensix_core, RiscType::BRISC);

            // Releasing the other RISCs before BRISC has set their reset PCs would start them in zeroed L1.
            ASSERT_TRUE(wait_for_value(*cluster, chip_id, tensix_core, BRISC_CONFIGURATION_DONE_ADDRESS, 1))
                << "BRISC did not finish configuring the reset PCs on " << tensix_core.str();

            for (const auto& configuration_of_risc_core : configurations_of_risc_cores) {
                auto& [code_address, counter_address, code_program, risc_core] = configuration_of_risc_core;
                risc_cores = risc_cores | risc_core;

                cluster->write_to_device(
                    code_program.data(), code_program.size() * sizeof(uint32_t), chip_id, tensix_core, code_address);
            }

            cluster->l1_membar(chip_id, {tensix_core});

            cluster->deassert_risc_reset(chip_id, tensix_core, risc_cores);

            for (const auto& configuration_of_risc_core : configurations_of_risc_cores) {
                auto& [code_address, counter_address, code_program, risc_core] = configuration_of_risc_core;

                EXPECT_TRUE(counter_advances(*cluster, chip_id, tensix_core, counter_address)) << risc_core;
            }

            cluster->l1_membar(chip_id, {tensix_core});

            cluster->assert_risc_reset(chip_id, tensix_core, risc_cores);

            for (const auto& configuration_of_risc_core : configurations_of_risc_cores) {
                auto [code_address, counter_address, code_program, risc_core] = configuration_of_risc_core;

                cluster->read_from_device(
                    &first_readback_value, chip_id, tensix_core, counter_address, sizeof(first_readback_value));

                cluster->read_from_device(
                    &second_readback_value, chip_id, tensix_core, counter_address, sizeof(second_readback_value));

                EXPECT_EQ(first_readback_value, second_readback_value);
            }
        }
    }
}

INSTANTIATE_TEST_SUITE_P(
    AllTriscNcriscCoreCombinations,
    ClusterAssertDeassertRiscsTest,
    ::testing::ValuesIn(ClusterAssertDeassertRiscsTest::generate_all_risc_cores_combinations()));

// Covers get_risc_reset_state, which the tests above never read: they observe RISCs executing
// rather than the reported reset state. Only BRISC is released, since deasserting TRISCs or NCRISC
// requires the arch specific configuration program that TriscNcriscAssertDeassertTest installs.
TEST(TestRiscProgram, RiscResetStateRoundTrip) {
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    const tt::ARCH arch = cluster->get_tt_device(0)->get_arch();
    if (arch != tt::ARCH::WORMHOLE_B0 && arch != tt::ARCH::BLACKHOLE) {
        GTEST_SKIP() << "Tensix soft reset masks are only defined for Wormhole and Blackhole.";
    }

    constexpr uint64_t brisc_code_address = 0x20;

    for (const ChipId chip_id : cluster->get_target_device_ids()) {
        const CoreCoord tensix_core = cluster->get_soc_descriptor(chip_id).get_cores(CoreType::TENSIX)[0];

        cluster->assert_risc_reset(chip_id, tensix_core, RiscType::ALL_TENSIX);

        EXPECT_EQ(cluster->get_risc_reset_state(chip_id, tensix_core) & RiscType::ALL_TENSIX, RiscType::ALL_TENSIX)
            << "chip " << chip_id << ": not all Tensix RISCs reported in reset after asserting ALL_TENSIX";

        // BRISC must park in a defined program before it is released: SOFT_RESET is mapped into its
        // own address space, so a core executing stale L1 can clear its own reset bit. The trampoline
        // and the program cover every address BRISC fetches, so the rest of L1 is left alone.
        cluster->write_to_device(&BRISC_TRAMPOLINE_JMP, sizeof(BRISC_TRAMPOLINE_JMP), chip_id, tensix_core, 0);
        cluster->write_to_device(
            simple_brisc_program.data(),
            simple_brisc_program.size() * sizeof(uint32_t),
            chip_id,
            tensix_core,
            brisc_code_address);
        cluster->l1_membar(chip_id, {tensix_core});

        cluster->deassert_risc_reset(chip_id, tensix_core, RiscType::BRISC, /*staggered_start=*/true);

        EXPECT_EQ(
            cluster->get_risc_reset_state(chip_id, tensix_core) & RiscType::ALL_TENSIX,
            RiscType::ALL_TENSIX_TRISCS | RiscType::NCRISC)
            << "chip " << chip_id << ": BRISC should be the only Tensix RISC out of reset";

        cluster->assert_risc_reset(chip_id, tensix_core, RiscType::BRISC);

        EXPECT_EQ(cluster->get_risc_reset_state(chip_id, tensix_core) & RiscType::ALL_TENSIX, RiscType::ALL_TENSIX)
            << "chip " << chip_id << ": BRISC should be back in reset";
    }
}

TEST(TestRiscProgram, StartDeviceWithValidRiscProgram) {
    std::unique_ptr<Cluster> cluster =
        test_utils::make_default_test_cluster(ClusterOptions{.num_host_mem_ch_per_mmio_device = 1});
    constexpr uint64_t write_address = 0x1000;

    test_utils::safe_test_cluster_start(cluster.get());

    // Initialize random data.
    size_t data_size = 1024;
    std::vector<uint8_t> data(data_size, 0);
    std::iota(data.begin(), data.end(), uint8_t{0});

    for (auto chip_id : cluster->get_target_device_ids()) {
        const SocDescriptor& soc_desc = cluster->get_soc_descriptor(chip_id);

        CoreCoord any_core = soc_desc.get_cores(CoreType::TENSIX)[0];

        cluster->write_to_device(data.data(), data_size, chip_id, any_core, write_address);

        cluster->wait_for_non_mmio_flush(chip_id);
    }

    // Now read back the data.
    for (auto chip_id : cluster->get_target_device_ids()) {
        const SocDescriptor& soc_desc = cluster->get_soc_descriptor(chip_id);

        const CoreCoord any_core = soc_desc.get_cores(CoreType::TENSIX)[0];

        std::vector<uint8_t> readback_data(data_size, 0);
        cluster->read_from_device(readback_data.data(), chip_id, any_core, write_address, data_size);

        ASSERT_EQ(data, readback_data);
    }

    cluster->close_device();
}

// Destroying a started Cluster must close the device. safe_test_cluster_start() leaves BRISC executing the
// no-op kernel it parked in L1, and the Cluster destructor has to put it back in reset -- otherwise the core
// keeps running with no owner left in the process. This test deliberately never calls close_device(): the
// destructor is what is under test.
TEST(TestRiscProgram, ClusterDestructorClosesDevice) {
    if (is_simulation_test()) {
        GTEST_SKIP() << "Reopening the device after the Cluster is destroyed needs a PCI device id.";
    }

    int pci_device_id = 0;
    CoreCoord tensix_core;

    {
        std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

        const tt::ARCH arch = cluster->get_tt_device(0)->get_arch();
        if (arch != tt::ARCH::WORMHOLE_B0 && arch != tt::ARCH::BLACKHOLE) {
            GTEST_SKIP() << "Tensix soft reset masks are only defined for Wormhole and Blackhole.";
        }

        test_utils::safe_test_cluster_start(cluster.get());

        const ChipId chip_id = *cluster->get_target_mmio_device_ids().begin();
        pci_device_id = cluster->get_tt_device(chip_id)->get_communication_device_id();
        tensix_core = cluster->get_soc_descriptor(chip_id).get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED)[0];

        // Wormhole releases BRISC through start_device()'s ARC message, but Blackhole's deassert_risc_resets()
        // is a no-op, so release it here to be sure there is something for the destructor to undo. Safe on
        // both: safe_test_cluster_start() left the no-op kernel in L1 for BRISC to execute.
        cluster->deassert_risc_reset(chip_id, tensix_core, RiscType::BRISC, /*staggered_start=*/true);

        ASSERT_EQ(cluster->get_risc_reset_state(chip_id, tensix_core) & RiscType::BRISC, RiscType::NONE)
            << "BRISC is not running, so the destructor has nothing to undo";
    }

    // init_device() is required: without the SocDescriptor it builds, the device cannot translate tensix_core.
    std::unique_ptr<TTDevice> tt_device = create_tt_device(pci_device_id);
    tt_device->set_power_state(PowerState::HIGH);
    tt_device->init_device();

    const RiscType reset_state = tt_device->get_risc_reset_state(tensix_core);

    EXPECT_EQ(reset_state & RiscType::ALL_TENSIX, RiscType::ALL_TENSIX)
        << "Tensix RISCs still out of reset after the Cluster was destroyed";
}

// On simulated Quasar: write/read loopback on the first Tensix core, then assert/deassert ALL_NEO_DMS and a
// custom DM mask. Checks only that the masks are accepted, not that the released DMs run anything.
TEST(TestRiscProgram, SimpleApiTest) {
    if (!is_simulation_test()) {
        GTEST_SKIP() << "SimpleApiTest is currently sim-only.";
    }

    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();
    if (cluster->get_tt_device(0)->get_arch() != tt::ARCH::QUASAR) {
        GTEST_SKIP() << "SimpleApiTest releases NEO data movement cores, which only Quasar has.";
    }

    for (auto chip_id : cluster->get_target_device_ids()) {
        const SocDescriptor& soc_desc = cluster->get_soc_descriptor(chip_id);
        const CoreCoord core = soc_desc.get_cores(CoreType::TENSIX)[0];

        std::vector<uint32_t> wdata = {1, 2, 3, 4, 5};
        std::vector<uint32_t> rdata(wdata.size(), 0);

        cluster->write_to_device(wdata.data(), wdata.size() * sizeof(uint32_t), chip_id, core, 0x100);
        cluster->read_from_device(rdata.data(), chip_id, core, 0x100, rdata.size() * sizeof(uint32_t));
        ASSERT_EQ(wdata, rdata);

        cluster->assert_risc_reset(chip_id, core, RiscType::ALL_NEO_DMS);
        cluster->deassert_risc_reset(chip_id, core, RiscType::ALL_NEO_DMS, /*staggered_start=*/true);

        const RiscType example_dm_cores = RiscType::DM0 | RiscType::DM1 | RiscType::DM7;
        cluster->assert_risc_reset(chip_id, core, example_dm_cores);
        cluster->deassert_risc_reset(chip_id, core, example_dm_cores, /*staggered_start=*/true);
    }
}
