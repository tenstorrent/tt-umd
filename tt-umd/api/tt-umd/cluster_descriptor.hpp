// SPDX-FileCopyrightText: © 2023 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>  // IWYU pragma: export
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "tt-umd/cluster_description.hpp"  // IWYU pragma: export
#include "tt-umd/soc_descriptor.hpp"       // IWYU pragma: export
#include "tt-umd/tt_device/tt_device.hpp"  // IWYU pragma: export
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/cluster_types.hpp"  // IWYU pragma: export
#include "tt-umd/types/communication_protocol.hpp"
#include "tt-umd/types/io_window_config.hpp"  // IWYU pragma: export
#include "tt-umd/types/risc_type.hpp"         // IWYU pragma: export
#include "tt-umd/types/xy_pair.hpp"
#include "tt-umd/utils/lock_manager.hpp"  // IWYU pragma: export
#include "tt-umd/utils/semver.hpp"
#include "tt-umd/utils/timeouts.hpp"  // IWYU pragma: export

namespace tt::umd {
class Cluster;
class ClusterDescriptor;

/**
 * Builds a cluster descriptor from a plain description of the cluster and derives its lookup tables.
 * Throws if the description is inconsistent, e.g. chips of different architectures, a link naming an unknown chip,
 * a channel linked to two different endpoints, or PCIe details on a chip that is not MMIO capable.
 * @param check_board_chip_count Warn when a board holds a different number of chips than its type has. Turn off
 * when the description leaves chips out on purpose, e.g. when remote chips were not discovered.
 * @param check_harvesting_counts Warn when a chip's harvesting masks don't match what its board type harvests on
 * silicon. Turn off for simulated chips, which harvest whatever their image models.
 */
std::unique_ptr<ClusterDescriptor> create_cluster_descriptor(
    ClusterDescription description, bool check_board_chip_count = true, bool check_harvesting_counts = true);

class ClusterDescriptor {
    friend std::unique_ptr<ClusterDescriptor> create_cluster_descriptor(
        ClusterDescription description, bool check_board_chip_count, bool check_harvesting_counts);

public:
    /* Construction related functions. */
    ClusterDescriptor() = default;

    /**
     * Serializes the cluster descriptor to a YAML string.
     */
    std::string serialize() const;

    /**
     * Serializes the cluster descriptor to a YAML file.
     * @param dest_file Path to the file where the descriptor will be serialized. If empty filename is passed, the
     * default randomly generated path will be used.
     */
    std::filesystem::path serialize_to_file(const std::filesystem::path &dest_file = "") const;

    /**
     * Creates a cluster descriptor from a YAML file.
     * @param cluster_descriptor_file_path Path to the YAML file containing the cluster descriptor.
     */
    static std::unique_ptr<ClusterDescriptor> create_from_yaml(const std::string &cluster_descriptor_file_path);

    /**
     * Creates a cluster descriptor from a YAML file content.
     * @param cluster_descriptor_file_content Content of the YAML file containing the cluster descriptor.
     */
    static std::unique_ptr<ClusterDescriptor> create_from_yaml_content(
        const std::string &cluster_descriptor_file_content);

    /**
     * Creates a mock cluster descriptor with the given logical device IDs and architecture.
     * This function is used to create mock cluster descriptor yaml files, for example for simulation.
     * @param logical_device_ids Vector of logical device IDs to be included in the mock cluster.
     * @param arch Architecture of the mock cluster.
     */
    static std::unique_ptr<ClusterDescriptor> create_mock_cluster(
        const std::unordered_set<ChipId> &logical_device_ids, tt::ARCH arch, bool noc_translation_enabled);

    /**
     * Creates a constrained cluster descriptor that only contains the chips specified in target_chip_ids.
     * @param full_cluster_desc Pointer to the full cluster descriptor from which the constrained descriptor will be
     * created.
     * @param target_chip_ids Set of logical chip IDs for filtering.
     */
    static std::unique_ptr<ClusterDescriptor> create_constrained_cluster_descriptor(
        const ClusterDescriptor *full_cluster_desc, const std::unordered_set<ChipId> &target_chip_ids = {});

    /* Cluster id of the accelerator group this descriptor describes. */

    /**
     * Returns the cluster id: a unique string identifying the group of Tenstorrent accelerators
     * connected to a common host / controller / root complex. One cluster descriptor describes one
     * such group.
     *
     * The value is currently that group's bare metal hostname, because that is what the factory
     * system descriptor and the fabric topology solver join on. Semantically this identifies the
     * accelerator group and not a machine, so the value scheme can change without the field
     * changing meaning.
     *
     * Set when parsing a YAML that carries the key, and by discovery from
     * TopologyDiscoveryOptions::cluster_id or the OS hostname. It does not change over a
     * descriptor's lifetime, so there is no setter.
     *
     * Empty when the YAML omitted the key and discovery did not stamp one. That is the case for
     * every descriptor written before this field existed, and is not an error.
     */
    const std::optional<std::string> &get_cluster_id() const;

    /* Getters for various chip related information. */

    /**
     * Return whether a chip is connected through a PCIe link.
     *
     * @param chip_id Logical chip id to check.
     */
    bool is_chip_mmio_capable(const ChipId chip_id) const;

    /**
     * Opposite of is_chip_mmio_capable.
     *
     * @param chip_id Logical chip id to check.
     */
    bool is_chip_remote(const ChipId chip_id) const;

    /**
     * Returns the number of chips in the cluster descriptor.
     */
    std::size_t get_number_of_chips() const;

    /**
     * Returns a set of logical chip IDs for all chips in the cluster descriptor.
     */
    const std::unordered_set<ChipId> &get_all_chips() const;

    /**
     * Function to help with sorting the passed set into a vector such that local chips are first, followed by remote
     * chips.
     */
    std::vector<ChipId> get_chips_local_first(const std::unordered_set<ChipId> &chips) const;

    /**
     * Returns the architecture of the cluster. Throws an exception if the architecture is Invalid or there are no
     * chips.
     */
    tt::ARCH get_arch() const;

    /**
     * Returns the architecture of a specific chip.
     * @param chip_id Logical chip ID to get the architecture for.
     */
    tt::ARCH get_arch(ChipId chip_id) const;

    /**
     * Returns the board type of a specific chip.
     * @param chip_id Logical chip ID to get the board type for.
     */
    BoardType get_board_type(ChipId chip_id) const;

    /**
     * Returns a set of chips present on a specific board.
     * @param board_id Board ID to use for checking the chips.
     */
    std::unordered_set<ChipId> get_board_chips(const uint64_t board_id) const;

    /**
     * Returns board ID for a chip.
     * @param chip Logical chip ID to get the board ID for.
     */
    uint64_t get_board_id_for_chip(const ChipId chip) const;

    /**
     * Returns the board ID of a chip's board in the 20-digit format, as 20 hex digits, or std::nullopt if the board
     * was not flashed with one. Unlike get_board_id_for_chip(), it identifies the board uniquely.
     * @param chip Logical chip ID to get the extended board ID for.
     */
    std::optional<std::string> get_extended_board_id_for_chip(const ChipId chip) const;

    std::unordered_set<ChipId> get_chips_from_same_boards(const std::unordered_set<ChipId> &chips) const;

    /**
     * Returns the map of logical chip IDs and information on whether NOC translation table is enabled for that chip.
     */
    const std::unordered_map<ChipId, bool> &get_noc_translation_table_en() const;

    /**
     * Returns the map of logical chip IDs and their ETH coordinates as reported by the routing firmware.
     */
    const std::unordered_map<ChipId, EthCoord> &get_chip_locations() const;

    /**
     * Return ETH coordinates as reported by the routing firmware for given logical chip ID.
     */
    EthCoord get_chip_location(const ChipId chip) const;

    /**
     * Returns the map of logical chip IDs and their ETH locations as reported by the routing firmware.
     */
    const std::unordered_map<ChipId, uint64_t> &get_chip_unique_ids() const;

    // True only when the ids came from the source (a chip_unique_ids block, or real hardware).
    // False when they were synthesized for backward compatibility, in which case they are stable
    // WITHIN a process but say nothing about which physical chip they name -- so they must not be
    // used as a cross-process identity.
    bool has_authentic_chip_unique_ids() const;

    /**
     * Returns the map of logical chip IDs and their PCIe ids as reported by the operating system.
     */
    const std::unordered_map<ChipId, ChipId> &get_chips_with_mmio() const;

    /**
     * Returns the harvesting masks for a given chip ID.
     * @param chip_id Logical chip ID to get the harvesting masks for.
     */
    HarvestingMasks get_harvesting_masks(ChipId chip_id) const;

    /* Connection related functions. */
    /**
     * Returns the closest PCIe connected chip. If passed chip is a PCIe chip, it will return itself.
     * @param chip Logical chip id to check, can be a PCIe or remote chip.
     */
    ChipId get_closest_mmio_capable_chip(const ChipId chip) const;

    /*
     * Returns the pairs of channels that are connected where the first entry in the pair corresponds to the argument
     * ordering when calling the function An empty result implies that the two chips do not share any direct connection.
     * @param first Logical chip id of the first chip.
     * @param second Logical chip id of the second chip.
     */
    std::vector<std::tuple<EthernetChannel, EthernetChannel>> get_directly_connected_ethernet_channels_between_chips(
        const ChipId &first, const ChipId &second) const;

    /**
     * Returns a map representing all ethernet connections within the cluster.
     * The map returned maps each chip and its core to a pair representing the remote chip's logical id and its core.
     * All connections are bidirectional (each connection is reported twice).
     */
    const std::unordered_map<ChipId, std::unordered_map<EthernetChannel, std::tuple<ChipId, EthernetChannel>>> &
    get_ethernet_connections() const;

    /**
     * Returns a map representing all ethernet connections going outside of the cluster.
     * The map returned maps each chip and its core to a pair representing the remote chip's unique id and its core.
     * All connections are bidirectional (each connection is reported twice).
     *
     * Note that in previous function the logical chip id is returned, but here we return unique chip id so it can be
     * matched with another cluster descriptor's information.
     */
    const std::unordered_map<ChipId, std::unordered_map<EthernetChannel, std::tuple<uint64_t, EthernetChannel>>> &
    get_ethernet_connections_to_remote_devices() const;
    const std::unordered_map<ChipId, std::unordered_set<ChipId>> &get_chips_grouped_by_closest_mmio() const;

    /**
     * Returns wether the ethernet core has an active ethernet link.
     */
    bool ethernet_core_has_active_ethernet_link(ChipId local_chip, EthernetChannel local_ethernet_channel) const;
    std::tuple<ChipId, EthernetChannel> get_chip_and_channel_of_remote_ethernet_core(
        ChipId local_chip, EthernetChannel local_ethernet_channel) const;

    /**
     * Returns the set of active ethernet channels for a given chip.
     * @param chip_id Logical chip ID to check for active ethernet channels.
     */
    std::set<uint32_t> get_active_eth_channels(ChipId chip_id) const;

    /**
     * Returns the set of idle ethernet channels for a given chip.
     * Idle channels are those that are not currently used by any active ethernet link.
     * @param chip_id Logical chip ID to check for idle ethernet channels.
     */
    std::set<uint32_t> get_idle_eth_channels(ChipId chip_id) const;

    uint8_t get_asic_location(ChipId chip_id) const;

    IODeviceType get_io_device_type() const;

    uint16_t get_bus_id(ChipId chip_id) const;

    const std::unordered_map<ChipId, uint16_t> &get_chip_to_bus_id() const;

    const std::unordered_map<ChipId, std::string> &get_chip_pci_bdfs() const;

    /*
     * Returns the number of lanes each PCIe-attached MMIO chip's link trained to, as captured at
     * topology discovery. Every such chip has an entry; it is std::nullopt if the count couldn't be read.
     */
    const std::unordered_map<ChipId, std::optional<uint32_t>> &get_chip_pcie_lane_counts() const;

    std::optional<uint8_t> get_tray_id(ChipId chip_id) const;

    const std::vector<ChipId> &get_unhealthy_devices() const { return unhealthy_devices; }

    std::optional<SemVer> get_cluster_eth_fw_version() const { return eth_fw_version; }

    std::optional<FirmwareBundleVersion> get_cluster_firmware_bundle_version() const { return fw_bundle_version; }

    IODeviceType get_cluster_io_device_type() const { return io_device_type; }

    using DeviceHealthError = tt::umd::DeviceHealthError;

    const std::map<ChipId, std::vector<DeviceHealthError>> &get_health_errors() const { return health_errors; }

private:
    ClusterDescriptor(ClusterDescription description, bool check_board_chip_count, bool check_harvesting_counts);

    void add_chip(ChipId chip_id, ChipDescription chip);
    void add_ethernet_link(const EthLink &link);
    void add_remote_ethernet_link(const RemoteEthLink &link);
    // Links may name chips that were found but are unhealthy.
    bool is_known_chip(ChipId chip_id) const;
    void log_topology() const;

    int get_ethernet_link_coord_distance(const EthCoord &location_a, const EthCoord &location_b) const;

    // Helpers during construction of cluster descriptor.
    void add_chip_to_board(ChipId chip_id, uint64_t board_id);

    void merge_cluster_ids();
    // Resolves each remote chip's closest MMIO chip once, so lookups stay const.
    void fill_closest_mmio_chip_cache();
    void fill_chips_grouped_by_closest_mmio();

    // Centralize mock/simulator-only default values that are not coming from YAML.
    void fill_mock_hardcoded_data(ChipId logical_id);

    // Verify for some common mistakes.
    //
    // check_harvesting_counts compares each chip's harvesting masks against what its board type
    // harvests on silicon. A simulator harvests whatever its image models, so callers building one
    // turn it off; the masks are still read from the device either way.
    bool verify_cluster_descriptor_info(bool check_board_chip_count = true, bool check_harvesting_counts = true);

    // Return the default randomly generated path for serializing cluster descriptors.
    std::filesystem::path get_default_cluster_descriptor_file_path() const;

    bool verify_board_info_for_chips(bool check_chip_count = true);

    bool verify_same_architecture();

    bool verify_harvesting_information();

    static std::unordered_set<ChipId> get_target_chip_ids_from_visible_devices(
        const ClusterDescriptor *full_cluster_desc);

    static void apply_chip_id_remapping(
        ClusterDescriptor *remapped,
        const ClusterDescriptor *desc,
        const std::unordered_map<ChipId, ChipId> &old_to_new);

    std::unordered_map<ChipId, std::unordered_map<EthernetChannel, std::tuple<ChipId, EthernetChannel>>>
        ethernet_connections;
    // TODO: unify uint64_t with ChipUID.
    std::unordered_map<ChipId, std::unordered_map<EthernetChannel, std::tuple<uint64_t, EthernetChannel>>>
        ethernet_connections_to_remote_devices;
    std::unordered_map<ChipId, EthCoord> chip_locations;
    // reverse map: rack/shelf/y/x -> chip_id
    std::map<int, std::map<int, std::map<int, std::map<int, ChipId>>>> coords_to_chip_ids;
    std::unordered_map<ChipId, ChipId> chips_with_mmio;
    std::unordered_set<ChipId> all_chips;
    std::unordered_map<ChipId, bool> noc_translation_enabled;
    std::unordered_map<ChipId, ChipId> closest_mmio_chip_cache;
    std::unordered_map<ChipId, BoardType> chip_board_type;
    std::unordered_map<ChipId, std::unordered_set<ChipId>> chips_grouped_by_closest_mmio;
    std::unordered_map<ChipId, tt::ARCH> chip_arch;
    std::unordered_map<ChipId, uint64_t> chip_unique_ids;
    bool authentic_chip_unique_ids = false;
    std::map<ChipId, std::set<uint32_t>> active_eth_channels;
    std::map<ChipId, std::set<uint32_t>> idle_eth_channels;
    std::map<uint64_t, std::unordered_set<ChipId>> board_to_chips;
    std::map<ChipId, uint8_t> asic_locations;
    std::unordered_map<ChipId, uint64_t> chip_to_board_id;
    std::unordered_map<ChipId, std::string> chip_extended_board_ids;
    std::unordered_map<ChipId, std::string> chip_pci_bdfs;
    std::unordered_map<ChipId, std::optional<uint32_t>> chip_pcie_lane_counts;

    std::map<ChipId, HarvestingMasks> harvesting_masks_map;

    std::vector<ChipId> unhealthy_devices;
    std::map<ChipId, std::vector<DeviceHealthError>> health_errors;

    // Unset on descriptors written before this field existed, and on mock descriptors that were
    // never given one. Consumers fall back to whatever they used before in that case.
    std::optional<std::string> cluster_id;

    IODeviceType io_device_type = IODeviceType::PCIe;

    // Bus ID needs to be cached in cluster descriptor for use to pin chip location for UBB trays.
    std::unordered_map<ChipId, uint16_t> chip_to_bus_id;

    std::optional<FirmwareBundleVersion> fw_bundle_version;

    // Will have value only if there are ETH cores on chips in the cluster.
    std::optional<SemVer> eth_fw_version;
};
}  // namespace tt::umd
