// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "tt-umd/cluster_descriptor.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/topology/topology_discovery_options.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/eth_training_status.hpp"
#include "tt-umd/utils/semver.hpp"
#include "tt-umd/utils/timeouts.hpp"

namespace tt::umd {

// Architecture-independent discovery walk behind TopologyDiscovery::discover(). Each architecture
// derives from it and supplies the hooks that read its firmware and ethernet state.
class TopologyDiscoveryBase {
public:
    // Picks the implementation for the architecture found on the requested transport and runs it.
    static std::pair<std::unique_ptr<ClusterDescriptor>, std::map<ChipId, std::unique_ptr<TTDevice>>> run(
        const TopologyDiscoveryOptions& options);

    virtual ~TopologyDiscoveryBase() = default;

protected:
    TopologyDiscoveryBase(
        std::shared_ptr<SocArchDescriptor> soc_arch_descriptor, const TopologyDiscoveryOptions& options);

    static std::unique_ptr<TopologyDiscoveryBase> create_topology_discovery(const TopologyDiscoveryOptions& options);

    virtual tt::ARCH get_topology_arch() const = 0;

    std::unique_ptr<ClusterDescriptor> create_ethernet_map();

    void get_connected_devices();

    void discover_remote_devices();

    // A remote device's RemoteCommunication is created the moment its gateway first reaches it, knowing only the
    // gateway links trained by then. Once discovery is done, spread each one's transfers over every active link of its
    // gateway.
    void tunnel_remote_devices_over_all_gateway_links();

    std::unique_ptr<ClusterDescriptor> fill_cluster_descriptor_info();

    virtual void wait_eth_cores_training(
        TTDevice* tt_device, std::chrono::milliseconds timeout_ms = timeout::ETH_TRAINING_TIMEOUT);

    virtual bool is_board_id_included(uint64_t board_id) const;

    // Returns mangled remote board id from local ETH core.
    // This information can still be used to unique identify a board.
    // eth_core should be in physical (NOC0) coordinates.
    virtual uint64_t get_remote_board_id(TTDevice* tt_device, CoreCoord eth_core) = 0;

    // Returns mangled local board id from local ETH core.
    // This information can still be used to unique identify a board.
    // eth_core should be in physical (NOC0) coordinates.
    virtual uint64_t get_local_board_id(TTDevice* tt_device, CoreCoord eth_core) = 0;

    // eth_core should be in NoC 0 coordinates.
    virtual uint64_t get_local_asic_id(TTDevice* tt_device, CoreCoord eth_core) = 0;

    // eth_core should be in NoC 0 coordinates.
    virtual uint64_t get_remote_asic_id(TTDevice* tt_device, CoreCoord eth_core) = 0;

    virtual bool is_eth_port_disabled(TTDevice* tt_device, CoreCoord eth_core) { return false; }

    virtual bool eth_heartbeat_running(TTDevice* tt_device, uint64_t asic_id, CoreCoord eth_core);

    virtual uint32_t get_eth_heartbeat(TTDevice* tt_device, CoreCoord eth_core) = 0;

    virtual uint32_t get_eth_postcode(TTDevice* tt_device, CoreCoord eth_core) = 0;

    uint64_t get_asic_id(TTDevice* tt_device);

    // False when the architecture's ETH cores run no firmware discovery can read. Its devices are then
    // discovered as unconnected chips, and the ID used to tell them apart is not reported as their identity.
    virtual bool is_ethernet_discoverable() const { return true; }

    // The ETH cores discovery reads from: all of the device's, or none where ethernet is not discoverable.
    std::vector<CoreCoord> get_discoverable_eth_cores(TTDevice* tt_device) const;

    // The extended board ID the device's firmware reports, if any.
    virtual std::optional<std::string> get_extended_board_id(TTDevice* tt_device);

    virtual uint64_t get_unconnected_device_id(TTDevice* tt_device) = 0;

    virtual std::optional<EthCoord> get_local_eth_coord(TTDevice* tt_device, CoreCoord eth_core) = 0;

    virtual std::optional<EthCoord> get_remote_eth_coord(TTDevice* tt_device, CoreCoord eth_core) = 0;

    virtual uint32_t get_remote_eth_channel(TTDevice* tt_device, CoreCoord local_eth_core) = 0;

    // API exposed as a temporary workaround for issue: https://tenstorrent.atlassian.net/browse/SYS-2064.
    // This is used for querying the logical remote eth channel on Multi-Host Blackhole P150 systems, where
    // we don't have access to the ethernet harvesting mask for the remote device.
    // Logic in this API can be placed in get_remote_eth_channel, and patch_eth_connections can be removed,
    // once the issue outlined in the ticket is resolved (at which point, UMD can directly query the logical
    // ethernet channel for the remote device on all board types).
    virtual uint32_t get_logical_remote_eth_channel(TTDevice* tt_device, CoreCoord local_eth_core) = 0;

    virtual bool is_using_eth_coords() = 0;

    // eth_core should be in NoC 0 coordinates.
    virtual std::unique_ptr<TTDevice> create_remote_device(
        std::optional<EthCoord> eth_coord,
        TTDevice* gateway_device,
        std::set<uint32_t> gateway_eth_channels,
        const std::shared_ptr<SocArchDescriptor>& soc_arch_descriptor = nullptr) = 0;

    TTDevice* get_tt_device(const uint64_t asic_id);

    // Configure some TopologyDiscovery paramaters from first discovered device.
    virtual void init_first_device(TTDevice* tt_device) = 0;

    EthTrainingStatus get_eth_training_status(TTDevice* tt_device, const CoreCoord eth_core);

    virtual void verify_routing_firmware_state(TTDevice* tt_device, uint64_t asic_id, const CoreCoord eth_core) = 0;

    // This is hack to report proper logical ETH IDs, since eth id on ETH core on Blackhole
    // does not take harvesting into consideration. This function will be overridden just for Blackhole.
    virtual void patch_eth_connections();

    virtual void retrain_eth_cores() = 0;

    std::map<uint64_t, std::unique_ptr<TTDevice>> devices_to_discover;
    std::map<uint64_t, std::unique_ptr<TTDevice>> devices;
    std::unordered_map<uint64_t, ChipId> asic_id_to_chip_id;

    std::unordered_map<uint64_t, EthCoord> eth_coords;

    std::vector<std::pair<std::pair<uint64_t, uint32_t>, std::pair<uint64_t, uint32_t>>> ethernet_connections;

    std::vector<std::pair<std::pair<uint64_t, uint32_t>, std::pair<uint64_t, uint32_t>>>
        ethernet_connections_to_remote_devices;

    // All board ids that should be included in the cluster descriptor.
    std::unordered_set<uint64_t> board_ids;

    std::unordered_map<uint64_t, std::set<uint32_t>> active_eth_channels_per_device;

    // It's required to know which chip should be used for remote communication.
    std::map<uint64_t, uint64_t> remote_asic_id_to_mmio_device_id;

    std::map<uint64_t, std::vector<ClusterDescriptor::DeviceHealthError>> health_errors;

    // Set when running on a Galaxy (UBB). All chips on a UBB share one board ID, and discovery groups chips by
    // board ID. When TT_VISIBLE_DEVICES hides some chips of a tray, the hidden ones would look like they belong
    // to a remote board even though they are PCIe-attached to this host. To avoid that, in this mode the
    // ASIC ID is used as the board ID, so every chip acts as its own board.
    // The real board ID is still reported in the ClusterDescriptor, since it is read from telemetry.
    bool galaxy_mode = false;

    const TopologyDiscoveryOptions options;

    // Reads the ETH FW version from the core's L1 over the configured NOC.
    virtual SemVer get_eth_fw_version_from_core(TTDevice* tt_device, CoreCoord eth_core) = 0;

    virtual bool verify_eth_core_fw_version(TTDevice* tt_device, uint64_t asic_id, CoreCoord eth_core);

    virtual void verify_fw_bundle_version(TTDevice* tt_device, uint64_t asic_id);

    // The expected ETH FW version, matching the version shipped in the firmware bundle.
    // If there is no available expected version, we use the version from the first discovered local device.
    std::optional<SemVer> expected_eth_fw_version;

    // The FW bundle version found on the first discovered local device, that needs
    // to match with all of the other discovered FW bundle versions on all devices.
    std::optional<FirmwareBundleVersion> first_fw_bundle_version;

private:
    // Initializes the device. On success returns true. On a recoverable initialization failure, logs
    // the error, records the structured error in health_errors keyed by the device's mocked (unhealthy)
    // ASIC ID, and returns false. Rethrows when device_init_failure_action is THROW.
    bool init_device(TTDevice* tt_device, ChipId chip_id, std::chrono::milliseconds timeout);

    // Take an enumerated local device through initialization and file it for discovery: assign its
    // chip id, initialize it (recording the failure under a mocked ASIC id if that does not
    // succeed), run the first-device checks, wait on its ethernet cores, note its board id, and
    // record it under its ASIC id. device_id identifies the device in log messages only.
    void add_local_device(std::unique_ptr<TTDevice> tt_device, int device_id);

    // Next available ChipId.
    ChipId next_chip_id = 0;

    ChipId get_next_chip_id() { return next_chip_id++; }

    // Mock ASIC ID assigned to unhealthy devices whose ASIC ID can't be determined.
    static constexpr uint64_t UNHEALTHY_ASIC_ID_PREFIX = 0xDEADDEAD;

    static uint64_t generate_unhealthy_asic_id(ChipId chip_id) { return chip_id | (UNHEALTHY_ASIC_ID_PREFIX << 32); }

    static bool is_marked_unhealthy(uint64_t asic_id) { return (asic_id >> 32) == (UNHEALTHY_ASIC_ID_PREFIX); }

    // A shared descriptor for all created SocDescriptors in TTDevices.
    std::shared_ptr<SocArchDescriptor> soc_arch_descriptor_ = nullptr;
};

}  // namespace tt::umd
