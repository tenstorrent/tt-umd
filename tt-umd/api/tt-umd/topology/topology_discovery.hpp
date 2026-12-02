// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <map>
#include <memory>
#include <string>
#include <utility>

#include "tt-umd/cluster_descriptor.hpp"
#include "tt-umd/topology/topology_discovery_options.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"

namespace tt::umd {

/**
 * @brief Settings for discovering the chips a simulator models, rather than the host's own.
 *
 * A simulation backend has no OS device enumeration, so the image is asked which endpoints it
 * exposes and a device is created for each. io_device_type stays PCIe: a simulator models PCIe.
 */
struct SimulationDiscoveryOptions {
    /**
     * @brief Path to the simulator (a libttsim .so) whose chips discovery should walk.
     */
    std::string simulator_path;

    /**
     * @brief Number of host memory channels to give each simulated device.
     */
    int num_host_mem_channels = 0;
};

// TopologyDiscovery creates cluster descriptor after discovering all devices connected to the system.
class TopologyDiscovery {
public:
    static std::pair<std::unique_ptr<ClusterDescriptor>, std::map<ChipId, std::unique_ptr<TTDevice>>> discover(
        const TopologyDiscoveryOptions& options = {});

#ifdef TT_UMD_BUILD_SIMULATION
    // Same as discover(), but walks the chips the given simulator models instead of the host's own.
    static std::pair<std::unique_ptr<ClusterDescriptor>, std::map<ChipId, std::unique_ptr<TTDevice>>>
    discover_simulation(const SimulationDiscoveryOptions& simulation, const TopologyDiscoveryOptions& options = {});
#endif  // TT_UMD_BUILD_SIMULATION

    // The static discover functions are the only entry points; there is nothing for a caller to construct.
    TopologyDiscovery() = delete;

    virtual ~TopologyDiscovery() = default;
};

}  // namespace tt::umd
