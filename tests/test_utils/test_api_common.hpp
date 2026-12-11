// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// This file holds Cluster specific API examples.

#pragma once

#include <fmt/format.h>
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <ostream>
#include <stdexcept>
#include <tuple>
#include <vector>

#include "test_utils/assembly_programs_for_tests.hpp"
#include "tt-umd-workload/cluster.hpp"

using namespace tt::umd;

using RiscCoreProgramConfig = std::tuple<uint64_t, uint32_t, std::array<uint32_t, 6>, RiscType>;

// One ClusterAssertDeassertRiscsTest case: a non-empty subset of the RISC cores to bring up together,
// plus that subset's position in the generated list. The index is what lets the test spread its cases
// over the available chips instead of re-running every case on every chip.
struct RiscSetUnderTest {
    size_t index;
    std::vector<RiscCoreProgramConfig> riscs;
};

// Without this gtest prints the parameter as a raw byte dump in failure messages.
inline void PrintTo(const RiscSetUnderTest& risc_set, std::ostream* os) {
    *os << "case " << risc_set.index << " {";
    for (size_t i = 0; i < risc_set.riscs.size(); i++) {
        *os << (i == 0 ? "" : ", ") << std::get<RiscType>(risc_set.riscs[i]);
    }
    *os << "}";
}

class ClusterAssertDeassertRiscsTest : public ::testing::TestWithParam<RiscSetUnderTest> {
public:
    static constexpr uint64_t trisc0_code_address = 0x20000;
    static constexpr uint64_t trisc1_code_address = 0x30000;
    static constexpr uint64_t trisc2_code_address = 0x40000;
    static constexpr uint64_t ncrisc_code_address = 0x50000;

    static constexpr uint32_t trisc0_counter_address = 0x2000;
    static constexpr uint32_t trisc1_counter_address = 0x3000;
    static constexpr uint32_t trisc2_counter_address = 0x4000;
    static constexpr uint32_t ncrisc_counter_address = 0x5000;

    static constexpr uint32_t register_instruction = 0x737;

    static std::vector<RiscSetUnderTest> generate_all_risc_cores_combinations() {
        // This lambda has the same program as counter_brisc_program and it changes the location
        // where the counter is stored.
        // Note: This address must have the first 4 nibbles set to 0 as the machine instruction used is lui
        // which expects this behavior
        constexpr auto make_counter_program = [](uint32_t counter_address_instruction) constexpr {
            std::array<uint32_t, 6> instructions = {counter_brisc_program};  // first element is a placeholder
            instructions[0] = counter_address_instruction;
            return instructions;
        };

        constexpr std::array<uint32_t, 6> trisc0_program{
            make_counter_program(trisc0_counter_address | register_instruction)};
        constexpr std::array<uint32_t, 6> trisc1_program{
            make_counter_program(trisc1_counter_address | register_instruction)};
        constexpr std::array<uint32_t, 6> trisc2_program{
            make_counter_program(trisc2_counter_address | register_instruction)};
        constexpr std::array<uint32_t, 6> ncrisc_program{
            make_counter_program(ncrisc_counter_address | register_instruction)};

        std::vector<RiscCoreProgramConfig> triscs_and_ncrisc{
            {trisc0_code_address, trisc0_counter_address, trisc0_program, RiscType::TRISC0},
            {trisc1_code_address, trisc1_counter_address, trisc1_program, RiscType::TRISC1},
            {trisc2_code_address, trisc2_counter_address, trisc2_program, RiscType::TRISC2},
            {ncrisc_code_address, ncrisc_counter_address, ncrisc_program, RiscType::NCRISC}};

        const auto all_trisc_and_ncrisc_combinations = generate_all_non_empty_risc_core_combinations(triscs_and_ncrisc);

        return all_trisc_and_ncrisc_combinations;
    }

private:
    static std::vector<RiscSetUnderTest> generate_all_non_empty_risc_core_combinations(
        const std::vector<RiscCoreProgramConfig>& cores) {
        std::vector<RiscSetUnderTest> risc_core_combinations;
        const size_t n = cores.size();

        for (size_t bitmask = 1; bitmask < (1 << n); ++bitmask) {
            std::vector<RiscCoreProgramConfig> risc_core_subset;
            for (size_t i = 0; i < n; ++i) {
                if (bitmask & (1 << i)) {
                    risc_core_subset.push_back(cores[i]);
                }
            }
            risc_core_combinations.push_back({risc_core_combinations.size(), std::move(risc_core_subset)});
        }
        return risc_core_combinations;
    }
};

inline bool is_galaxy_board_type(tt::BoardType board_type) {
    return board_type == tt::BoardType::UBB_WORMHOLE || board_type == tt::BoardType::UBB_BLACKHOLE ||
           board_type == tt::BoardType::UBB_BLACKHOLE_CF || board_type == tt::BoardType::UBB_BLACKHOLE_2;
}

// Helper function to detect if the cluster is a Galaxy configuration, including 4U and 6U configurations.
inline bool is_galaxy_configuration(Cluster* cluster) {
    return !cluster->get_target_device_ids().empty() &&
           is_galaxy_board_type(cluster->get_cluster_description()->get_board_type(0));
}

// Returns the top-left (lowest x, lowest y) and bottom-right (highest x, highest y) TENSIX cores
// in translated coordinates for the given SoC descriptor.
inline std::vector<CoreCoord> get_tensix_corners(const SocDescriptor& soc_desc) {
    const auto cores = soc_desc.get_cores(tt::CoreType::TENSIX, tt::CoordSystem::TRANSLATED);
    if (cores.empty()) {
        throw std::runtime_error("No TENSIX cores found in SoC descriptor");
    }
    CoreCoord top_left = cores[0];
    CoreCoord bottom_right = cores[0];
    for (const auto& core : cores) {
        if (core.x < top_left.x || core.y < top_left.y) {
            top_left = core;
        }
        if (core.x > bottom_right.x || core.y > bottom_right.y) {
            bottom_right = core;
        }
    }
    return {top_left, bottom_right};
}

class ClusterReadWriteL1Test : public ::testing::TestWithParam<ClusterOptions> {
public:
    // Size of one probe block, in bytes.
    static constexpr size_t BLOCK_SIZE = 256;

    // Fill `block` with a pattern that no other `seed` produces.
    static void fill_block(std::array<uint8_t, BLOCK_SIZE>& block, size_t seed) {
        for (size_t i = 0; i < BLOCK_SIZE; i++) {
            block[i] = static_cast<uint8_t>((i + seed) % 256);
        }
    }

    // Write a distinct pattern at `offset`, read it back, and compare.
    void expect_round_trip(
        Cluster& cluster, tt::ChipId chip_id, const CoreCoord& core, uint64_t offset, uint32_t seed) {
        SCOPED_TRACE(fmt::format("core {} offset {:#x}", core.str(), offset));

        fill_block(data_, seed);
        readback_.fill(0);

        cluster.write_to_device(data_.data(), BLOCK_SIZE, chip_id, core, offset);
        cluster.wait_for_non_mmio_flush(chip_id);
        cluster.read_from_device(readback_.data(), chip_id, core, offset, BLOCK_SIZE);

        EXPECT_EQ(data_, readback_);
    }

protected:
    std::array<uint8_t, BLOCK_SIZE> data_{};
    std::array<uint8_t, BLOCK_SIZE> readback_{};
};

// Safe L1 address for use in API tests. Low addresses (e.g. 0x10) are reserved on Blackhole
// by ARC firmware (doppler throttle state), so tests must start at or above this address.
// In some cases you also have to be careful about not overwriting the membar address.
constexpr uint64_t SAFE_IO_L1_ADDRESS = 0x1000;

// True when the test should run against a simulator, indicated by TT_UMD_SIMULATOR
// pointing at the simulator binary directory.
inline bool is_simulation_test() { return std::getenv("TT_UMD_SIMULATOR") != nullptr; }

// True when the simulator under test is TTSim, which is a shared library rather than an RTL build directory.
inline bool is_ttsim_test() {
    return is_simulation_test() && std::filesystem::path(std::getenv("TT_UMD_SIMULATOR")).extension() == ".so";
}
