// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// The public simulator query that holds in every build of UMD: where a simulator's SoC descriptor is.

#include <gtest/gtest.h>

#include <filesystem>
#include <string>

#include "tests/test_utils/simulator_layout.hpp"
#include "tt-umd/simulation/simulator_info.hpp"

using namespace tt::umd;
using tt::umd::test_utils::SimulatorLayout;

TEST(SimulatorInfo, FindsSocDescriptorBesideTTSimLibrary) {
    const SimulatorLayout simulator;
    const std::filesystem::path library = simulator.add_ttsim_library();
    const std::filesystem::path soc_descriptor = simulator.add_soc_descriptor("quasar_32_arch.yaml");

    const std::string found = find_simulator_soc_descriptor_path(library);

    ASSERT_FALSE(found.empty());
    EXPECT_TRUE(std::filesystem::equivalent(found, soc_descriptor));
}

TEST(SimulatorInfo, TTSimLibraryWithoutSocDescriptorShipsNone) {
    const SimulatorLayout simulator;

    EXPECT_EQ(find_simulator_soc_descriptor_path(simulator.add_ttsim_library()), "");
}

TEST(SimulatorInfo, FindsSocDescriptorInsideRtlDirectory) {
    const SimulatorLayout simulator;
    const std::filesystem::path soc_descriptor = simulator.add_soc_descriptor("quasar_32_arch.yaml");

    const std::string found = find_simulator_soc_descriptor_path(simulator.directory());

    ASSERT_FALSE(found.empty());
    EXPECT_TRUE(std::filesystem::equivalent(found, soc_descriptor));
}

TEST(SimulatorInfo, RtlDirectoryWithoutSocDescriptorShipsNone) {
    const SimulatorLayout simulator;

    EXPECT_EQ(find_simulator_soc_descriptor_path(simulator.directory()), "");
}
