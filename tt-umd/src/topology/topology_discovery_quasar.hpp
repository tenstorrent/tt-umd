// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <utility>

#include "topology/topology_discovery_base.hpp"
#include "tt-umd/cluster_descriptor.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/topology/topology_discovery_options.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/communication_protocol.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/utils/semver.hpp"

namespace tt::umd {

// Builds the device of an endpoint cluster from the transport, the endpoint options and the package's descriptor.
using TTDeviceCreator = std::function<std::unique_ptr<TTDevice>(
    IODeviceType transport,
    const EndpointDiscoveryOptions& endpoint,
    const std::shared_ptr<SocArchDescriptor>& descriptor)>;

/**
 * Discovery of one Quasar-architecture package at a register endpoint
 * (TopologyDiscoveryOptions::endpoint): one chip, id 0, MMIO capable, laid out by the SoC descriptor,
 * with no ethernet links. The eth cores of a chiplet package are ethernet chiplet CCEs, which run no ethernet
 * firmware, so the base walk runs with link-training waits and remote discovery off and reads nothing
 * from them.
 *
 * tenstorrent/tt-umd#3576 replaces the rule "one chip per endpoint, laid out by the descriptor".
 */
class TopologyDiscoveryQuasar : public TopologyDiscoveryBase {
public:
    /**
     * @param descriptor The package's descriptor, handed to @p create_device.
     * @param options Discovery options with `endpoint` set; anything else is an error::RuntimeError.
     * `discover_remote_devices` and `wait_on_ethernet_link_training` are not read.
     * @param create_device Builds the device of the endpoint. Tests pass one that builds a model over
     * mock bus transports.
     */
    TopologyDiscoveryQuasar(
        std::shared_ptr<SocArchDescriptor> descriptor,
        const TopologyDiscoveryOptions& options,
        TTDeviceCreator create_device = static_cast<std::unique_ptr<TTDevice> (*)(
            IODeviceType, const EndpointDiscoveryOptions&, const std::shared_ptr<SocArchDescriptor>&)>(
            &create_tt_device));

    /**
     * Runs discovery. Returns the cluster descriptor and the devices by chip id.
     *
     * @throws error::RuntimeError on a second call: the first one handed the device over.
     */
    std::pair<std::unique_ptr<ClusterDescriptor>, std::map<ChipId, std::unique_ptr<TTDevice>>> discover();

protected:
    tt::ARCH get_topology_arch() const override { return tt::ARCH::QUASAR; }

    std::unique_ptr<TTDevice> create_endpoint_device(
        IODeviceType transport, const EndpointDiscoveryOptions& endpoint) override;

    // A chiplet package has no firmware bundle and no ethernet firmware, so the hooks the walk reaches
    // read nothing from the device.
    void init_first_device(TTDevice* tt_device) override {}

    void retrain_eth_cores() override {}

    void verify_fw_bundle_version(TTDevice* tt_device, uint64_t asic_id) override {}

    uint64_t get_local_board_id(TTDevice* tt_device, CoreCoord eth_core) override { return 0; }

    // One package per endpoint, so one id serves.
    uint64_t get_local_asic_id(TTDevice* tt_device, CoreCoord eth_core) override { return 0; }

    uint64_t get_unconnected_device_id(TTDevice* tt_device) override { return 0; }

    bool is_using_eth_coords() override { return false; }

    // The remaining hooks are pure in the base and are called only from its ethernet loop and its
    // link-training wait, both of which the options this class gives the base turn off. Each throws.
    uint64_t get_remote_board_id(TTDevice* tt_device, CoreCoord eth_core) override;
    uint64_t get_remote_asic_id(TTDevice* tt_device, CoreCoord eth_core) override;
    uint32_t get_eth_heartbeat(TTDevice* tt_device, CoreCoord eth_core) override;
    uint32_t get_eth_postcode(TTDevice* tt_device, CoreCoord eth_core) override;
    std::optional<EthCoord> get_local_eth_coord(TTDevice* tt_device, CoreCoord eth_core) override;
    std::optional<EthCoord> get_remote_eth_coord(TTDevice* tt_device, CoreCoord eth_core) override;
    uint32_t get_remote_eth_channel(TTDevice* tt_device, CoreCoord local_eth_core) override;
    uint32_t get_logical_remote_eth_channel(TTDevice* tt_device, CoreCoord local_eth_core) override;
    std::unique_ptr<TTDevice> create_remote_device(
        std::optional<EthCoord> eth_coord,
        TTDevice* gateway_device,
        std::set<uint32_t> gateway_eth_channels,
        const std::shared_ptr<SocArchDescriptor>& soc_arch_descriptor) override;
    void verify_routing_firmware_state(TTDevice* tt_device, uint64_t asic_id, const CoreCoord eth_core) override;
    SemVer get_eth_fw_version_from_core(TTDevice* tt_device, CoreCoord eth_core) override;

private:
    bool discovered_ = false;
    std::shared_ptr<SocArchDescriptor> descriptor_;
    TTDeviceCreator create_device_;
};

}  // namespace tt::umd
