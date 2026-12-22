// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>

#include "topology/topology_discovery_base.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/core_coordinates.hpp"

namespace tt::umd {
struct TopologyDiscoveryOptions;

/**
 * Discovery for Quasar, whose devices have no firmware to query and no ethernet to walk yet.
 *
 * Every locally reachable device is discovered as an unconnected chip. Ethernet is not
 * discoverable, so the walk never reaches the ethernet hooks; they throw, so that a path reaching
 * them before this class learns to read Quasar ethernet fails here instead of reading addresses
 * that mean nothing on Quasar.
 */
class TopologyDiscoveryQuasar : public TopologyDiscoveryBase {
public:
    TopologyDiscoveryQuasar(
        std::shared_ptr<SocArchDescriptor> soc_arch_descriptor, const TopologyDiscoveryOptions& options) :
        TopologyDiscoveryBase(std::move(soc_arch_descriptor), options) {}

protected:
    tt::ARCH get_topology_arch() const override { return tt::ARCH::QUASAR; }

    /**
     * No firmware reports an ASIC ID, so the device's number on its transport stands in for it: it
     * is unique among the devices of one discovery run, though not across hosts or reboots.
     */
    uint64_t get_unconnected_device_id(TTDevice* tt_device) override;

    bool is_ethernet_discoverable() const override { return false; }

    bool is_using_eth_coords() override { return false; }

    void init_first_device(TTDevice* tt_device) override {}

    void retrain_eth_cores() override {}

    /** No firmware bundle is reported, so there is no version to hold devices to. */
    void verify_fw_bundle_version(TTDevice* tt_device, uint64_t asic_id) override {}

    /** No firmware reports one. */
    std::optional<std::string> get_extended_board_id(TTDevice* tt_device) override { return std::nullopt; }

    uint64_t get_remote_board_id(TTDevice* tt_device, CoreCoord eth_core) override;

    uint64_t get_local_board_id(TTDevice* tt_device, CoreCoord eth_core) override;

    uint64_t get_local_asic_id(TTDevice* tt_device, CoreCoord eth_core) override;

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

    void verify_routing_firmware_state(TTDevice* tt_device, uint64_t asic_id, CoreCoord eth_core) override;

    SemVer get_eth_fw_version_from_core(TTDevice* tt_device, CoreCoord eth_core) override;
};

}  // namespace tt::umd
