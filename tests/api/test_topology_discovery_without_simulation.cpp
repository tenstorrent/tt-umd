// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

#include "tt-umd/topology/topology_discovery.hpp"
#include "tt-umd/topology/topology_discovery_options.hpp"
#include "tt-umd/utils/error.hpp"

using namespace tt::umd;

// A build without simulation support must refuse a simulator request instead of discovering silicon in its place.
TEST(TopologyDiscoveryWithoutSimulation, SimulationOptionNeedsSimulationSupport) {
    // An existing file, so the refusal cannot come from a missing simulator.
    const std::filesystem::path simulator_path =
        std::filesystem::temp_directory_path() / "topology_discovery_without_simulation_libttsim.so";
    std::ofstream(simulator_path).close();

    TopologyDiscoveryOptions options;
    options.simulation = SimulationDiscoveryOptions{.simulator_path = simulator_path.string()};

    EXPECT_THROW(TopologyDiscovery::discover(options), error::UmdException<error::RuntimeError>);

    std::filesystem::remove(simulator_path);
}
