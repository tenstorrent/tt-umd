// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// The per-architecture choice of topology discovery. An IP client with its own variant of an
// architecture provides its own file in place of this one.

#include <memory>
#include <utility>

#include "topology/topology_discovery_base.hpp"
#include "topology/topology_discovery_blackhole.hpp"
#include "topology/topology_discovery_wormhole.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

std::unique_ptr<TopologyDiscoveryBase> TopologyDiscoveryBase::create_arch_topology_discovery(
    tt::ARCH arch, std::shared_ptr<SocArchDescriptor> soc_arch_descriptor, const TopologyDiscoveryOptions& options) {
    switch (arch) {
        case tt::ARCH::WORMHOLE_B0:
            return std::make_unique<TopologyDiscoveryWormhole>(std::move(soc_arch_descriptor), options);
        case tt::ARCH::BLACKHOLE:
            return std::make_unique<TopologyDiscoveryBlackhole>(std::move(soc_arch_descriptor), options);
        default:
            UMD_THROW(error::RuntimeError, "Unsupported architecture for topology discovery.");
    }
}

}  // namespace tt::umd
