// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "topology/topology_discovery_grendel.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <set>

#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt-umd/utils/semver.hpp"

namespace tt::umd {

namespace {

[[noreturn]] void throw_no_ethernet() {
    UMD_THROW(error::RuntimeError, "Topology discovery does not support Quasar ethernet yet.");
}

}  // namespace

uint64_t TopologyDiscoveryGrendel::get_unconnected_device_id(TTDevice* tt_device) {
    return static_cast<uint64_t>(tt_device->get_communication_device_id());
}

uint64_t TopologyDiscoveryGrendel::get_remote_board_id(TTDevice*, CoreCoord) { throw_no_ethernet(); }

uint64_t TopologyDiscoveryGrendel::get_local_board_id(TTDevice*, CoreCoord) { throw_no_ethernet(); }

uint64_t TopologyDiscoveryGrendel::get_local_asic_id(TTDevice*, CoreCoord) { throw_no_ethernet(); }

uint64_t TopologyDiscoveryGrendel::get_remote_asic_id(TTDevice*, CoreCoord) { throw_no_ethernet(); }

uint32_t TopologyDiscoveryGrendel::get_eth_heartbeat(TTDevice*, CoreCoord) { throw_no_ethernet(); }

uint32_t TopologyDiscoveryGrendel::get_eth_postcode(TTDevice*, CoreCoord) { throw_no_ethernet(); }

std::optional<EthCoord> TopologyDiscoveryGrendel::get_local_eth_coord(TTDevice*, CoreCoord) { throw_no_ethernet(); }

std::optional<EthCoord> TopologyDiscoveryGrendel::get_remote_eth_coord(TTDevice*, CoreCoord) { throw_no_ethernet(); }

uint32_t TopologyDiscoveryGrendel::get_remote_eth_channel(TTDevice*, CoreCoord) { throw_no_ethernet(); }

uint32_t TopologyDiscoveryGrendel::get_logical_remote_eth_channel(TTDevice*, CoreCoord) { throw_no_ethernet(); }

std::unique_ptr<TTDevice> TopologyDiscoveryGrendel::create_remote_device(
    std::optional<EthCoord>, TTDevice*, std::set<uint32_t>, const std::shared_ptr<SocArchDescriptor>&) {
    throw_no_ethernet();
}

void TopologyDiscoveryGrendel::verify_routing_firmware_state(TTDevice*, uint64_t, CoreCoord) { throw_no_ethernet(); }

SemVer TopologyDiscoveryGrendel::get_eth_fw_version_from_core(TTDevice*, CoreCoord) { throw_no_ethernet(); }

}  // namespace tt::umd
