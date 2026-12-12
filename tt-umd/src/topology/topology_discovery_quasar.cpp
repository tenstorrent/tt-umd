// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "topology/topology_discovery_quasar.hpp"

#include <fmt/format.h>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>

#include "tt-umd/utils/error.hpp"

namespace tt::umd {

// Names are prefixed: a unity build merges this anonymous namespace with those of its batch.
namespace {

[[noreturn]] void quasar_discovery_has_no_ethernet(const std::string& hook) {
    UMD_THROW(
        error::RuntimeError,
        fmt::format("TopologyDiscoveryQuasar finds no ethernet links, so {} has nothing to read.", hook));
}

// The options the base walk runs with: nothing waits on or walks the package's eth cores.
TopologyDiscoveryOptions quasar_walk_options(TopologyDiscoveryOptions options) {
    options.discover_remote_devices = false;
    options.wait_on_ethernet_link_training = false;
    return options;
}

}  // namespace

TopologyDiscoveryQuasar::TopologyDiscoveryQuasar(
    std::shared_ptr<SocArchDescriptor> descriptor,
    const TopologyDiscoveryOptions& options,
    TTDeviceCreator create_device) :
    TopologyDiscoveryBase(descriptor, quasar_walk_options(options)),
    descriptor_(std::move(descriptor)),
    create_device_(std::move(create_device)) {
    UMD_ASSERT(
        options.endpoint.has_value(),
        error::RuntimeError,
        "TopologyDiscoveryQuasar discovers one package at a register endpoint, and the options name no endpoint.");
}

std::pair<std::unique_ptr<ClusterDescriptor>, std::map<ChipId, std::unique_ptr<TTDevice>>>
TopologyDiscoveryQuasar::discover() {
    UMD_ASSERT(!discovered_, error::RuntimeError, "TopologyDiscoveryQuasar::discover() can run only once.");
    discovered_ = true;
    std::unique_ptr<ClusterDescriptor> cluster_descriptor = create_ethernet_map();
    std::map<ChipId, std::unique_ptr<TTDevice>> devices_by_chip_id;
    for (auto& [asic_id, device] : devices) {
        devices_by_chip_id[asic_id_to_chip_id.at(asic_id)] = std::move(device);
    }
    return {std::move(cluster_descriptor), std::move(devices_by_chip_id)};
}

std::unique_ptr<TTDevice> TopologyDiscoveryQuasar::create_endpoint_device(
    IODeviceType transport, const EndpointDiscoveryOptions& endpoint) {
    return create_device_(transport, endpoint, descriptor_);
}

uint64_t TopologyDiscoveryQuasar::get_remote_board_id(TTDevice*, CoreCoord) {
    quasar_discovery_has_no_ethernet("get_remote_board_id");
}

uint64_t TopologyDiscoveryQuasar::get_remote_asic_id(TTDevice*, CoreCoord) {
    quasar_discovery_has_no_ethernet("get_remote_asic_id");
}

uint32_t TopologyDiscoveryQuasar::get_eth_heartbeat(TTDevice*, CoreCoord) {
    quasar_discovery_has_no_ethernet("get_eth_heartbeat");
}

uint32_t TopologyDiscoveryQuasar::get_eth_postcode(TTDevice*, CoreCoord) {
    quasar_discovery_has_no_ethernet("get_eth_postcode");
}

std::optional<EthCoord> TopologyDiscoveryQuasar::get_local_eth_coord(TTDevice*, CoreCoord) {
    quasar_discovery_has_no_ethernet("get_local_eth_coord");
}

std::optional<EthCoord> TopologyDiscoveryQuasar::get_remote_eth_coord(TTDevice*, CoreCoord) {
    quasar_discovery_has_no_ethernet("get_remote_eth_coord");
}

uint32_t TopologyDiscoveryQuasar::get_remote_eth_channel(TTDevice*, CoreCoord) {
    quasar_discovery_has_no_ethernet("get_remote_eth_channel");
}

uint32_t TopologyDiscoveryQuasar::get_logical_remote_eth_channel(TTDevice*, CoreCoord) {
    quasar_discovery_has_no_ethernet("get_logical_remote_eth_channel");
}

std::unique_ptr<TTDevice> TopologyDiscoveryQuasar::create_remote_device(
    std::optional<EthCoord>, TTDevice*, std::set<uint32_t>, const std::shared_ptr<SocArchDescriptor>&) {
    quasar_discovery_has_no_ethernet("create_remote_device");
}

void TopologyDiscoveryQuasar::verify_routing_firmware_state(TTDevice*, uint64_t, const CoreCoord) {
    quasar_discovery_has_no_ethernet("verify_routing_firmware_state");
}

SemVer TopologyDiscoveryQuasar::get_eth_fw_version_from_core(TTDevice*, CoreCoord) {
    quasar_discovery_has_no_ethernet("get_eth_fw_version_from_core");
}

}  // namespace tt::umd
