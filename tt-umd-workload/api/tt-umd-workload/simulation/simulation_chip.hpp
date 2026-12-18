// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <filesystem>
#include <string>

// Code that reaches the Cluster and Chip API through this header keeps compiling until it includes cluster.hpp itself.
#include "tt-umd-workload/cluster.hpp"  // IWYU pragma: export
#include "tt-umd/simulation/simulator_paths.hpp"

namespace tt::umd {

// Holds the simulator path queries tt-metal still calls. A simulation Cluster's chips are LocalChip and RemoteChip,
// and get_simulation_backend (simulator_info.hpp) tells what simulates a device.
class [[deprecated("Use tt::umd::get_simulator_soc_descriptor_path()")]] SimulationChip {
public:
    SimulationChip() = delete;

    [[deprecated("Use tt::umd::get_simulator_soc_descriptor_path()")]] static std::string
    get_soc_descriptor_path_from_simulator_path(const std::filesystem::path& simulator_path) {
        return get_simulator_soc_descriptor_path(simulator_path);
    }

    [[deprecated("Use tt::umd::get_simulator_cluster_descriptor_path()")]] static std::string
    get_cluster_descriptor_path_from_simulator_path(const std::filesystem::path& simulator_path) {
        return get_simulator_cluster_descriptor_path(simulator_path);
    }
};

}  // namespace tt::umd
