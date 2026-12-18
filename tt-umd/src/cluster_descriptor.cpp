// SPDX-FileCopyrightText: © 2023 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd/cluster_descriptor.hpp"

#include <fmt/format.h>
#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <tt-logger/tt-logger.hpp>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "cluster_description_yaml.hpp"
#include "common/utils.hpp"
#include "tt-umd-utils/internal/disjoint_set.hpp"
#include "tt-umd-utils/internal/string_utils.hpp"
#include "tt-umd/arch/architecture_implementation_factory.hpp"
#include "tt-umd/arch/blackhole_implementation.hpp"
#include "tt-umd/arch/wormhole_implementation.hpp"
#include "tt-umd/coordinates/coordinate_manager.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt-umd/utils/semver.hpp"

namespace tt::umd {

bool ClusterDescriptor::ethernet_core_has_active_ethernet_link(
    ChipId local_chip, EthernetChannel local_ethernet_channel) const {
    return (this->ethernet_connections.find(local_chip) != this->ethernet_connections.end() &&
            this->ethernet_connections.at(local_chip).find(local_ethernet_channel) !=
                this->ethernet_connections.at(local_chip).end()) ||
           (this->ethernet_connections_to_remote_devices.find(local_chip) !=
                this->ethernet_connections_to_remote_devices.end() &&
            this->ethernet_connections_to_remote_devices.at(local_chip).find(local_ethernet_channel) !=
                this->ethernet_connections_to_remote_devices.at(local_chip).end());
}

std::tuple<ChipId, EthernetChannel> ClusterDescriptor::get_chip_and_channel_of_remote_ethernet_core(
    ChipId local_chip, EthernetChannel local_ethernet_channel) const {
    std::vector<std::tuple<EthernetChannel, EthernetChannel>> directly_connected_channels = {};
    if (this->all_chips.find(local_chip) == this->all_chips.end() ||
        this->ethernet_connections.at(local_chip).find(local_ethernet_channel) ==
            this->ethernet_connections.at(local_chip).end()) {
        return {};
    }

    const auto &[connected_chip, connected_channel] =
        this->ethernet_connections.at(local_chip).at(local_ethernet_channel);
    if (this->all_chips.find(connected_chip) == this->all_chips.end()) {
        return {};
    } else {
        return {connected_chip, connected_channel};
    }
}

// NOTE: It might be worthwhile to precompute this for every pair of directly connected chips, depending on how
// extensively router needs to use it
std::vector<std::tuple<EthernetChannel, EthernetChannel>>
ClusterDescriptor::get_directly_connected_ethernet_channels_between_chips(
    const ChipId &first, const ChipId &second) const {
    std::vector<std::tuple<EthernetChannel, EthernetChannel>> directly_connected_channels = {};
    if (this->all_chips.find(first) == this->all_chips.end() || this->all_chips.find(second) == this->all_chips.end()) {
        return {};
    }

    for (const auto &[first_ethernet_channel, connected_chip_and_channel] : this->ethernet_connections.at(first)) {
        if (std::get<0>(connected_chip_and_channel) == second) {
            directly_connected_channels.push_back({first_ethernet_channel, std::get<1>(connected_chip_and_channel)});
        }
    }

    return directly_connected_channels;
}

bool ClusterDescriptor::is_chip_mmio_capable(const ChipId chip_id) const {
    return this->chips_with_mmio.find(chip_id) != this->chips_with_mmio.end();
}

bool ClusterDescriptor::is_chip_remote(const ChipId chip_id) const { return !is_chip_mmio_capable(chip_id); }

// Returns the closest mmio chip to the given chip.
ChipId ClusterDescriptor::get_closest_mmio_capable_chip(const ChipId chip) const {
    log_trace(LogUMD, "get_closest_mmio_chip to chip{}", chip);

    if (this->is_chip_mmio_capable(chip)) {
        return chip;
    }

    auto it = closest_mmio_chip_cache.find(chip);
    if (it != closest_mmio_chip_cache.end()) {
        return it->second;
    }

    UMD_THROW(error::RuntimeError, fmt::format("Closest MMIO capable chip not found for chip {}.", chip));
}

void ClusterDescriptor::fill_closest_mmio_chip_cache() {
    for (const auto &[chip, board_id] : chip_to_board_id) {
        if (is_chip_mmio_capable(chip) || closest_mmio_chip_cache.find(chip) != closest_mmio_chip_cache.end()) {
            continue;
        }
        for (const ChipId &candidate_mmio_chip : board_to_chips.at(board_id)) {
            if (is_chip_mmio_capable(candidate_mmio_chip)) {
                closest_mmio_chip_cache[chip] = candidate_mmio_chip;
                break;
            }
        }
    }
}

namespace {

bool all_chips_have_unique_ids(const ClusterDescription &description) {
    return !description.chips.empty() &&
           std::all_of(description.chips.begin(), description.chips.end(), [](const auto &chip) {
               return chip.second.unique_id.has_value();
           });
}

}  // namespace

std::unique_ptr<ClusterDescriptor> create_cluster_descriptor(
    ClusterDescription description, bool check_board_chip_count, bool check_harvesting_counts) {
    return std::unique_ptr<ClusterDescriptor>(
        new ClusterDescriptor(std::move(description), check_board_chip_count, check_harvesting_counts));
}

ClusterDescriptor::ClusterDescriptor(
    ClusterDescription description, bool check_board_chip_count, bool check_harvesting_counts) :
    authentic_chip_unique_ids(all_chips_have_unique_ids(description)),
    unhealthy_devices(std::move(description.unhealthy_chips)),
    health_errors(std::move(description.health_errors)),
    cluster_id(std::move(description.cluster_id)),
    io_device_type(description.io_device_type),
    fw_bundle_version(description.fw_bundle_version),
    eth_fw_version(description.eth_fw_version) {
    for (auto &[chip_id, chip] : description.chips) {
        add_chip(chip_id, std::move(chip));
    }
    for (const EthLink &link : description.eth_links) {
        add_ethernet_link(link);
    }
    for (const RemoteEthLink &link : description.remote_eth_links) {
        add_remote_ethernet_link(link);
    }
    log_topology();

    merge_cluster_ids();
    fill_closest_mmio_chip_cache();
    fill_chips_grouped_by_closest_mmio();

    verify_cluster_descriptor_info(check_board_chip_count, check_harvesting_counts);
}

void ClusterDescriptor::add_chip(ChipId chip_id, ChipDescription chip) {
    all_chips.insert(chip_id);
    chip_arch.emplace(chip_id, chip.arch);
    chip_board_type.emplace(chip_id, chip.board_type);
    if (chip.board_id.has_value()) {
        add_chip_to_board(chip_id, *chip.board_id);
    }
    if (chip.extended_board_id.has_value()) {
        // Checked here so that the getter's 20 hex digit format holds for every source, hand-edited YAML included.
        const std::string &extended_board_id = *chip.extended_board_id;
        UMD_ASSERT(
            extended_board_id.size() == 20 &&
                extended_board_id.find_first_not_of("0123456789abcdef") == std::string::npos,
            error::RuntimeError,
            fmt::format(
                "Extended board ID '{}' of chip {} is not 20 lowercase hex digits.", extended_board_id, chip_id));
        chip_extended_board_ids.emplace(chip_id, std::move(*chip.extended_board_id));
    }
    // Placeholder ids are stable within the process but don't name a physical chip.
    chip_unique_ids.emplace(chip_id, chip.unique_id.value_or(static_cast<uint64_t>(chip_id) << 32));
    if (chip.eth_coord.has_value()) {
        const EthCoord &eth_coord = *chip.eth_coord;
        chip_locations.emplace(chip_id, eth_coord);
        coords_to_chip_ids[eth_coord.rack][eth_coord.shelf][eth_coord.y][eth_coord.x] = chip_id;
    }
    harvesting_masks_map.emplace(chip_id, chip.harvesting_masks);
    noc_translation_enabled.emplace(chip_id, chip.noc_translation_enabled);
    // Every chip has an entry, linked or not, so lookups by chip never miss.
    ethernet_connections.emplace(chip_id, std::unordered_map<EthernetChannel, std::tuple<ChipId, EthernetChannel>>{});
    active_eth_channels.emplace(chip_id, std::move(chip.active_eth_channels));
    idle_eth_channels.emplace(chip_id, std::move(chip.idle_eth_channels));
    if (chip.asic_location.has_value()) {
        asic_locations.emplace(chip_id, *chip.asic_location);
    }
    if (chip.pci_bus_id.has_value()) {
        chip_to_bus_id.emplace(chip_id, *chip.pci_bus_id);
    }
    if (chip.closest_mmio_chip.has_value()) {
        closest_mmio_chip_cache.emplace(chip_id, *chip.closest_mmio_chip);
    }

    if (!chip.mmio_device_id.has_value()) {
        if (chip.pci_bdf.has_value()) {
            UMD_THROW(
                error::RuntimeError, fmt::format("Chip {} has PCI BDF specified but is not MMIO mapped.", chip_id));
        }
        if (chip.pcie_lane_count.has_value()) {
            UMD_THROW(
                error::RuntimeError,
                fmt::format("Chip {} has PCIe lane count specified but is not MMIO mapped.", chip_id));
        }
        return;
    }
    chips_with_mmio.emplace(chip_id, *chip.mmio_device_id);
    // Every MMIO chip has an entry, empty when the lane count is unknown.
    chip_pcie_lane_counts.emplace(chip_id, chip.pcie_lane_count);
    if (chip.pci_bdf.has_value()) {
        chip_pci_bdfs.emplace(chip_id, std::move(*chip.pci_bdf));
    }
}

bool ClusterDescriptor::is_known_chip(ChipId chip_id) const {
    return all_chips.find(chip_id) != all_chips.end() ||
           std::find(unhealthy_devices.begin(), unhealthy_devices.end(), chip_id) != unhealthy_devices.end();
}

void ClusterDescriptor::add_ethernet_link(const EthLink &link) {
    auto add_direction = [this](
                             ChipId chip, EthernetChannel channel, ChipId remote_chip, EthernetChannel remote_channel) {
        if (!is_known_chip(chip)) {
            UMD_THROW(error::RuntimeError, fmt::format("Ethernet link names unknown chip {}.", chip));
        }
        auto [it, inserted] = ethernet_connections[chip].emplace(channel, std::make_tuple(remote_chip, remote_channel));
        if (!inserted && it->second != std::make_tuple(remote_chip, remote_channel)) {
            UMD_THROW(
                error::RuntimeError,
                fmt::format("Chip {} channel {} is linked to two different endpoints.", chip, channel));
        }
    };
    add_direction(link.chip_a, link.channel_a, link.chip_b, link.channel_b);
    add_direction(link.chip_b, link.channel_b, link.chip_a, link.channel_a);
}

void ClusterDescriptor::add_remote_ethernet_link(const RemoteEthLink &link) {
    if (!is_known_chip(link.chip)) {
        UMD_THROW(error::RuntimeError, fmt::format("Remote Ethernet link names unknown chip {}.", link.chip));
    }
    ethernet_connections_to_remote_devices[link.chip][link.channel] = {link.remote_unique_id, link.remote_channel};
}

void ClusterDescriptor::log_topology() const {
    log_debug(LogUMD, "Device IDs and Locations:");
    for (const auto &[chip_id, chip_location] : chip_locations) {
        log_debug(LogUMD, "\tchip: {}, coord: {}", chip_id, chip_location);
    }

    log_debug(LogUMD, "Ethernet Connectivity Descriptor:");
    for (const auto &[chip, chan_to_chip_chan_map] : ethernet_connections) {
        for (const auto &[chan, chip_and_chan] : chan_to_chip_chan_map) {
            log_debug(
                LogUMD,
                "\tchip: {}, chan: {}  <-->  chip: {}, chan: {}",
                chip,
                chan,
                std::get<0>(chip_and_chan),
                std::get<1>(chip_and_chan));
        }
    }

    log_debug(LogUMD, "Chip Coordinates:");
    for (const auto &[rack_id, rack_chip_map] : coords_to_chip_ids) {
        for (const auto &[shelf_id, shelf_chip_map] : rack_chip_map) {
            log_debug(LogUMD, "\tRack:{} Shelf:{}", rack_id, shelf_id);
            for (const auto &[row, row_chip_map] : shelf_chip_map) {
                std::stringstream row_chips;
                for (const auto &[col, chip_id] : row_chip_map) {
                    row_chips << chip_id << "\t";
                }
                log_debug(LogUMD, "\t\t{}", row_chips.str());
            }
        }
    }
}

std::unique_ptr<ClusterDescriptor> ClusterDescriptor::create_from_yaml(
    const std::string &cluster_descriptor_file_path) {
    return create_cluster_descriptor(load_cluster_description_yaml(cluster_descriptor_file_path));
}

template <typename T>
std::unordered_map<ChipId, T> filter_chip_collection(
    const std::unordered_map<ChipId, T> &collection, const std::unordered_set<ChipId> &chips) {
    std::unordered_map<ChipId, T> filtered_collection;
    for (const auto &[chip_id, val] : collection) {
        auto it = chips.find(chip_id);
        if (it != chips.end()) {
            filtered_collection.emplace(chip_id, val);
        }
    }
    return filtered_collection;
}

template <typename T>
std::map<ChipId, T> filter_chip_collection(
    const std::map<ChipId, T> &collection, const std::unordered_set<ChipId> &chips) {
    std::map<ChipId, T> filtered_collection;
    for (const auto &[chip_id, val] : collection) {
        auto it = chips.find(chip_id);
        if (it != chips.end()) {
            filtered_collection.emplace(chip_id, val);
        }
    }
    return filtered_collection;
}

template <typename T>
std::map<T, ChipId> filter_chip_collection(
    const std::map<T, ChipId> &collection, const std::unordered_set<ChipId> chips) {
    std::map<T, ChipId> filtered_collection;
    for (const auto &[val, chip_id] : collection) {
        auto it = chips.find(chip_id);
        if (it != chips.end()) {
            filtered_collection.emplace(val, chip_id);
        }
    }
    return filtered_collection;
}

std::unordered_set<ChipId> filter_chip_collection(
    const std::unordered_set<ChipId> &collection, const std::unordered_set<ChipId> &chips) {
    std::unordered_set<ChipId> filtered_collection;
    for (const auto &chip_id : collection) {
        auto it = chips.find(chip_id);
        if (it != chips.end()) {
            filtered_collection.emplace(chip_id);
        }
    }
    return filtered_collection;
}

namespace {
template <typename Map>
void remap_map_keys(Map &dst, const Map &src, const std::unordered_map<ChipId, ChipId> &old_to_new) {
    for (const auto &[k, v] : src) {
        auto it = old_to_new.find(k);
        if (it != old_to_new.end()) {
            dst.emplace(it->second, v);
        }
    }
}
}  // namespace

void ClusterDescriptor::apply_chip_id_remapping(
    ClusterDescriptor *remapped, const ClusterDescriptor *desc, const std::unordered_map<ChipId, ChipId> &old_to_new) {
    remap_map_keys(remapped->chip_locations, desc->chip_locations, old_to_new);
    remap_map_keys(remapped->chip_board_type, desc->chip_board_type, old_to_new);
    remap_map_keys(remapped->chip_arch, desc->chip_arch, old_to_new);
    remap_map_keys(remapped->chip_unique_ids, desc->chip_unique_ids, old_to_new);
    remapped->authentic_chip_unique_ids = desc->authentic_chip_unique_ids;
    remap_map_keys(remapped->noc_translation_enabled, desc->noc_translation_enabled, old_to_new);
    remap_map_keys(remapped->chip_to_bus_id, desc->chip_to_bus_id, old_to_new);
    remap_map_keys(remapped->chip_pci_bdfs, desc->chip_pci_bdfs, old_to_new);
    remap_map_keys(remapped->chip_pcie_lane_counts, desc->chip_pcie_lane_counts, old_to_new);
    remap_map_keys(remapped->harvesting_masks_map, desc->harvesting_masks_map, old_to_new);
    remap_map_keys(remapped->asic_locations, desc->asic_locations, old_to_new);
    remap_map_keys(remapped->chip_extended_board_ids, desc->chip_extended_board_ids, old_to_new);
    remap_map_keys(remapped->active_eth_channels, desc->active_eth_channels, old_to_new);
    remap_map_keys(remapped->idle_eth_channels, desc->idle_eth_channels, old_to_new);
    remap_map_keys(
        remapped->ethernet_connections_to_remote_devices, desc->ethernet_connections_to_remote_devices, old_to_new);

    // chips_with_mmio: value (mmio chip ID) also needs remapping; fallback to self if not found
    for (const auto &[old_id, mmio_val] : desc->chips_with_mmio) {
        auto it = old_to_new.find(old_id);
        if (it != old_to_new.end()) {
            ChipId new_mmio = old_to_new.count(mmio_val) ? old_to_new.at(mmio_val) : it->second;
            remapped->chips_with_mmio.emplace(it->second, new_mmio);
        }
    }

    // chip_to_board_id + board_to_chips
    remap_map_keys(remapped->chip_to_board_id, desc->chip_to_board_id, old_to_new);
    for (const auto &[chip_id, board_id] : remapped->chip_to_board_id) {
        remapped->board_to_chips[board_id].insert(chip_id);
    }

    // ethernet_connections: remap keys and remote_chip_id in each connection
    for (const auto &[chip_id, eth_conns] : desc->ethernet_connections) {
        auto it = old_to_new.find(chip_id);
        if (it == old_to_new.end()) {
            continue;
        }
        ChipId new_chip_id = it->second;
        for (const auto &[eth_id, conn] : eth_conns) {
            remapped->ethernet_connections[new_chip_id][eth_id] = {old_to_new.at(std::get<0>(conn)), std::get<1>(conn)};
        }
    }

    // coords_to_chip_ids: remap leaf chip IDs
    for (const auto &[rack_id, shelf_map] : desc->coords_to_chip_ids) {
        for (const auto &[shelf_id, y_map] : shelf_map) {
            for (const auto &[y_dim, x_map] : y_map) {
                for (const auto &[x_dim, chip_id] : x_map) {
                    remapped->coords_to_chip_ids[rack_id][shelf_id][y_dim][x_dim] = old_to_new.at(chip_id);
                }
            }
        }
    }

    // chips_grouped_by_closest_mmio: remap keys and set elements
    for (const auto &[chip_id, chip_group] : desc->chips_grouped_by_closest_mmio) {
        auto it = old_to_new.find(chip_id);
        if (it == old_to_new.end()) {
            continue;
        }
        ChipId new_chip_id = it->second;
        for (ChipId g : chip_group) {
            remapped->chips_grouped_by_closest_mmio[new_chip_id].insert(old_to_new.at(g));
        }
    }
}

std::unordered_set<ChipId> ClusterDescriptor::get_target_chip_ids_from_visible_devices(
    const ClusterDescriptor *full_cluster_desc) {
    const char *tt_visible_devices_env = std::getenv("TT_VISIBLE_DEVICES");
    if (!tt_visible_devices_env) {
        return full_cluster_desc->get_all_chips();
    }

    std::string tt_visible_devices_str(tt_visible_devices_env);
    if (tt_visible_devices_str.empty()) {
        return full_cluster_desc->get_all_chips();
    }

    std::vector<std::string> device_tokens = utils::split_string_by_comma(tt_visible_devices_str);

    std::unordered_set<ChipId> target_chip_ids;

    auto chip_bdfs = full_cluster_desc->get_chip_pci_bdfs();

    for (const auto &device_token : device_tokens) {
        // Check if token is BDF format (contains colon and dot).
        bool is_bdf = utils::is_bdf_string(device_token);

        if (is_bdf) {
            bool matched_bdf_pattern = false;
            for (const auto &[chip, bdf] : chip_bdfs) {
                if (bdf == device_token) {
                    target_chip_ids.insert(chip);
                    log_debug(LogUMD, "Added chip id {} with BDF {}.", chip, device_token);
                    matched_bdf_pattern = true;
                }
            }
            if (!matched_bdf_pattern) {
                UMD_THROW(
                    error::RuntimeError,
                    fmt::format(
                        "Invalid BDF in TT_VISIBLE_DEVICES: {}. Valid BDFs are part of the cluster descriptor.",
                        device_token));
            }
            continue;
        }

        bool is_integer = utils::is_integer_string(device_token);

        if (is_integer) {
            if (std::find(
                    full_cluster_desc->get_all_chips().begin(),
                    full_cluster_desc->get_all_chips().end(),
                    std::stoi(device_token)) != full_cluster_desc->get_all_chips().end()) {
                target_chip_ids.insert(std::stoi(device_token));
                log_debug(
                    LogUMD, "Added chip id {} because of token filter {}.", std::stoi(device_token), device_token);
            } else {
                UMD_THROW(
                    error::RuntimeError,
                    fmt::format(
                        "Invalid chip ID in TT_VISIBLE_DEVICES: {}. Valid ID needs to be in range of actual chip IDs "
                        "in "
                        "the cluster.",
                        device_token));
            }
        } else {
            UMD_THROW(
                error::RuntimeError,
                fmt::format(
                    "Invalid device identifier in TT_VISIBLE_DEVICES: {}.  Valid device identifiers are either "
                    "integers or "
                    "part of the BDF string.",
                    device_token));
        }
    }

    return target_chip_ids;
}

std::unordered_set<ChipId> ClusterDescriptor::get_chips_from_same_boards(
    const std::unordered_set<ChipId> &chips) const {
    std::unordered_set<ChipId> chips_from_same_boards;
    for (const auto &chip_id : chips) {
        uint64_t board_id = get_board_id_for_chip(chip_id);
        std::unordered_set<ChipId> chips_on_same_board = get_board_chips(board_id);
        chips_from_same_boards.insert(chips_on_same_board.begin(), chips_on_same_board.end());
    }
    return chips_from_same_boards;
}

std::unique_ptr<ClusterDescriptor> ClusterDescriptor::create_constrained_cluster_descriptor(
    const ClusterDescriptor *full_cluster_desc, const std::unordered_set<ChipId> &target_chip_ids) {
    std::unordered_set<ChipId> visible_chips;

    if (!target_chip_ids.empty()) {
        visible_chips = target_chip_ids;
    } else {
        visible_chips = get_target_chip_ids_from_visible_devices(full_cluster_desc);
    }

    // Expand to same boards only for multi-board topologies (e.g. T3K: 2 chips per N300).
    // Skip expansion for Galaxy-style (many chips per board) so TT_VISIBLE_DEVICES is honored.
    bool expand_to_same_boards = false;
    if (!full_cluster_desc->chip_to_board_id.empty()) {
        expand_to_same_boards = true;
        for (const auto &chip_id : visible_chips) {
            uint64_t board_id = full_cluster_desc->get_board_id_for_chip(chip_id);
            if (full_cluster_desc->get_board_chips(board_id).size() > 2) {
                expand_to_same_boards = false;
                break;
            }
        }
        if (expand_to_same_boards) {
            visible_chips = full_cluster_desc->get_chips_from_same_boards(visible_chips);
        }
    }

    std::unique_ptr<ClusterDescriptor> desc = std::make_unique<ClusterDescriptor>();

    desc->chip_locations = filter_chip_collection(full_cluster_desc->chip_locations, visible_chips);
    desc->chips_with_mmio = filter_chip_collection(full_cluster_desc->chips_with_mmio, visible_chips);
    desc->all_chips = filter_chip_collection(full_cluster_desc->all_chips, visible_chips);
    desc->noc_translation_enabled = filter_chip_collection(full_cluster_desc->noc_translation_enabled, visible_chips);
    // desc->closest_mmio_chip_cache is not copied intentionally, it could hold wrong information.
    desc->chip_board_type = filter_chip_collection(full_cluster_desc->chip_board_type, visible_chips);
    desc->chip_arch = filter_chip_collection(full_cluster_desc->chip_arch, visible_chips);
    desc->chip_unique_ids = filter_chip_collection(full_cluster_desc->chip_unique_ids, visible_chips);
    desc->authentic_chip_unique_ids = full_cluster_desc->authentic_chip_unique_ids;
    // Note that these preserve the full set of channels. So some channels will be reported as active
    // even though their corresponding entries won't be found in ethernet_connections. We want this behavior
    // so that the client doesn't try to do anything on these ETH cores which could break these links.
    desc->active_eth_channels = filter_chip_collection(full_cluster_desc->active_eth_channels, visible_chips);
    desc->idle_eth_channels = filter_chip_collection(full_cluster_desc->idle_eth_channels, visible_chips);

    desc->chip_to_bus_id = filter_chip_collection(full_cluster_desc->chip_to_bus_id, visible_chips);

    desc->harvesting_masks_map = filter_chip_collection(full_cluster_desc->harvesting_masks_map, visible_chips);

    desc->asic_locations = filter_chip_collection(full_cluster_desc->asic_locations, visible_chips);
    // Fewer chips, same accelerator group.
    desc->cluster_id = full_cluster_desc->cluster_id;
    desc->io_device_type = full_cluster_desc->io_device_type;
    desc->eth_fw_version = full_cluster_desc->eth_fw_version;
    desc->fw_bundle_version = full_cluster_desc->fw_bundle_version;

    desc->chip_to_board_id = filter_chip_collection(full_cluster_desc->chip_to_board_id, visible_chips);
    desc->chip_extended_board_ids = filter_chip_collection(full_cluster_desc->chip_extended_board_ids, visible_chips);
    for (const auto &[chip_id, board_id] : desc->chip_to_board_id) {
        desc->board_to_chips[board_id].insert(chip_id);
    }

    desc->chip_pci_bdfs = filter_chip_collection(full_cluster_desc->chip_pci_bdfs, visible_chips);
    desc->chip_pcie_lane_counts = filter_chip_collection(full_cluster_desc->chip_pcie_lane_counts, visible_chips);

    // Write explicitly filters for more complex structures.
    for (const auto &[chip_id, eth_connections] : full_cluster_desc->ethernet_connections) {
        if (visible_chips.find(chip_id) == visible_chips.end()) {
            continue;
        }

        for (const auto &[eth_id, connection] : eth_connections) {
            const auto &[remote_chip_id, remote_eth_id] = connection;
            if (visible_chips.find(remote_chip_id) != visible_chips.end()) {
                // Both chips are visible: keep as local connection.
                desc->ethernet_connections[chip_id][eth_id] = {remote_chip_id, remote_eth_id};
            } else {
                // Local chip is visible but remote chip is not: convert to remote connection
                // Look up the remote chip's unique_id from the full cluster descriptor.
                auto unique_id_it = full_cluster_desc->chip_unique_ids.find(remote_chip_id);
                if (unique_id_it != full_cluster_desc->chip_unique_ids.end()) {
                    desc->ethernet_connections_to_remote_devices[chip_id][eth_id] = {
                        unique_id_it->second, remote_eth_id};
                } else {
                    // Fallback: use chip_id as unique_id if not found (shouldn't happen in normal operation).
                    log_warning(
                        LogUMD,
                        "Remote chip {} unique_id not found in cluster descriptor, using chip_id as unique_id for "
                        "ethernet connection (chip: {}, eth_id: {}).",
                        remote_chip_id,
                        chip_id,
                        eth_id);
                    desc->ethernet_connections_to_remote_devices[chip_id][eth_id] = {
                        static_cast<uint64_t>(remote_chip_id), remote_eth_id};
                }
            }
        }
    }

    // Copy remote ethernet connections for visible chips (connects to devices outside this cluster).
    for (const auto &[chip_id, remote_eth_connections] : full_cluster_desc->ethernet_connections_to_remote_devices) {
        if (visible_chips.find(chip_id) == visible_chips.end()) {
            continue;
        }
        for (const auto &[eth_id, remote_chip_and_chan] : remote_eth_connections) {
            desc->ethernet_connections_to_remote_devices[chip_id][eth_id] = remote_chip_and_chan;
        }
    }

    for (const auto &[rack_id, shelf_map] : full_cluster_desc->coords_to_chip_ids) {
        for (const auto &[shelf_id, y_map] : shelf_map) {
            for (const auto &[y_dim, x_map] : y_map) {
                for (const auto &[x_dim, chip_id] : x_map) {
                    if (visible_chips.find(chip_id) == visible_chips.end()) {
                        continue;
                    }
                    desc->coords_to_chip_ids[rack_id][shelf_id][y_dim][x_dim] = chip_id;
                }
            }
        }
    }

    for (const auto &[chip_id, chip_group] : full_cluster_desc->chips_grouped_by_closest_mmio) {
        if (visible_chips.find(chip_id) == visible_chips.end()) {
            continue;
        }

        desc->chips_grouped_by_closest_mmio[chip_id] = filter_chip_collection(chip_group, visible_chips);
    }

    // When TT_VISIBLE_DEVICES filters to a subset (e.g. mock clusters), remap chip IDs to 0-based consecutive
    // indices. This matches silicon behavior where the cluster assigns logical IDs starting from 0.
    if (visible_chips.size() < full_cluster_desc->get_all_chips().size()) {
        std::vector<ChipId> ordered_chips = desc->get_chips_local_first(visible_chips);
        std::unordered_map<ChipId, ChipId> old_to_new;
        for (size_t i = 0; i < ordered_chips.size(); i++) {
            old_to_new[ordered_chips[i]] = static_cast<ChipId>(i);
        }

        auto remapped = std::make_unique<ClusterDescriptor>();
        remapped->cluster_id = desc->cluster_id;
        remapped->io_device_type = desc->io_device_type;
        remapped->eth_fw_version = desc->eth_fw_version;
        remapped->fw_bundle_version = desc->fw_bundle_version;

        for (const auto &[old_id, new_id] : old_to_new) {
            remapped->all_chips.insert(new_id);
        }
        apply_chip_id_remapping(remapped.get(), desc.get(), old_to_new);
        remapped->fill_closest_mmio_chip_cache();

        remapped->verify_cluster_descriptor_info();
        return remapped;
    }

    desc->fill_closest_mmio_chip_cache();
    return desc;
}

// Utility functions for TT_VISIBLE_DEVICES support in mock clusters.

/**
 * Generate deterministic BDF string for mock device logical IDs.
 * Uses format similar to real hardware: "0000:04:XX.0" where XX is based on logical ID.
 */
static std::string generate_mock_bdf(ChipId logical_id) {
    // Use a deterministic formula to generate BDF for mock devices
    // Start from bus 0x04 and increment device number based on logical ID.
    const int bus = 0x04 + (logical_id / 8);  // 8 devices per bus
    const int device = logical_id % 8;        // device number within bus
    const int function = 0;                   // always use function 0

    return fmt::format("{:04x}:{:02x}:{:02x}.{}", 0, bus, device, function);
}

/**
 * Generate deterministic board ID for mock device logical IDs.
 */
static uint64_t generate_mock_board_id(ChipId logical_id, BoardType board_type) {
    switch (board_type) {
        case BoardType::N150:
            return (0x18ULL << 36) + logical_id;
        default:
            return (0x40ULL << 36) + logical_id;
    }
}

std::unique_ptr<ClusterDescriptor> ClusterDescriptor::create_mock_cluster(
    const std::unordered_set<ChipId> &logical_device_ids, tt::ARCH arch, bool noc_translation_enabled) {
    std::unique_ptr<ClusterDescriptor> desc = std::make_unique<ClusterDescriptor>();

    BoardType board_type;
    HarvestingMasks harvesting_masks{0, 0, 0, 0};
    switch (arch) {
        case tt::ARCH::WORMHOLE_B0:
            board_type = BoardType::N150;
            break;
        case tt::ARCH::QUASAR:
            // TODO (#450): Add Quasar configuration. Until the hardware spec is finalized
            // we leave all harvesting masks at 0 rather than borrowing Blackhole's silicon
            // example, which doesn't apply to Quasar's ETH layout.
            board_type = BoardType::CUSTOM_BOARD;
            break;
        case tt::ARCH::BLACKHOLE:
            board_type = BoardType::CUSTOM_BOARD;
            // Example value from silicon machine.
            harvesting_masks.eth_harvesting_mask = 0x120;
            break;
        default:
            board_type = BoardType::CUSTOM_BOARD;
            log_error(LogUMD, "Unsupported architecture for mock cluster");
            break;
    }

    for (auto &logical_id : logical_device_ids) {
        desc->all_chips.insert(logical_id);
        EthCoord chip_location{0, logical_id, 0, 0, 0};
        desc->chip_locations.insert({logical_id, chip_location});
        desc->coords_to_chip_ids[chip_location.rack][chip_location.shelf][chip_location.y][chip_location.x] =
            logical_id;
        log_debug(tt::LogUMD, "{} - adding logical: {}", __FUNCTION__, logical_id);
        desc->chip_board_type.insert({logical_id, board_type});
        desc->chips_with_mmio.insert({logical_id, logical_id});
        desc->chip_arch.insert({logical_id, arch});
        desc->chip_unique_ids.insert({logical_id, logical_id});
        desc->noc_translation_enabled.insert({logical_id, noc_translation_enabled});
        desc->harvesting_masks_map.insert({logical_id, harvesting_masks});
        desc->add_chip_to_board(logical_id, generate_mock_board_id(logical_id, board_type));
        desc->fill_mock_hardcoded_data(logical_id);
    }
    desc->fill_chips_grouped_by_closest_mmio();

    desc->verify_cluster_descriptor_info();

    return desc;
}

void ClusterDescriptor::fill_mock_hardcoded_data(ChipId logical_id) {
    // Populate a deterministic unique ASIC ID for mock/simulator clusters so downstream code relying on it
    // functions correctly.
    static constexpr uint64_t kSimUniqueIdBase = 0x5AA5000000000000ULL;
    this->chip_unique_ids.insert({logical_id, kSimUniqueIdBase + static_cast<uint64_t>(logical_id)});

    // Provide placeholder PCI bus IDs to align with host motherboard mappings when running tests that expect
    // realistic bus/tray associations. Use a known X12DPG-QT6 ordering and repeat if more than 4 devices.
    static const uint16_t kMockBusIds[4] = {0x00b1, 0x00ca, 0x0031, 0x004b};
    this->chip_to_bus_id.insert({logical_id, kMockBusIds[logical_id % 4]});

    // Generate deterministic BDF for TT_VISIBLE_DEVICES BDF support.
    std::string bdf = generate_mock_bdf(logical_id);
    this->chip_pci_bdfs.insert({logical_id, bdf});
    this->chip_pcie_lane_counts.insert({logical_id, std::nullopt});

    // Provide a default ASIC location placeholder (0) for all chips; callers can override per-arch rules.
    this->asic_locations.insert({logical_id, static_cast<uint8_t>(0)});
}

namespace {

// Every per-chip YAML section refers to the chips listed under 'arch'.
ChipDescription &described_chip(ClusterDescription &description, ChipId chip_id) {
    auto it = description.chips.find(chip_id);
    if (it == description.chips.end()) {
        UMD_THROW(error::RuntimeError, fmt::format("Chip {} is not listed under 'arch' in the YAML.", chip_id));
    }
    return it->second;
}

void load_ethernet_connections_from_connectivity_descriptor(const YAML::Node &yaml, ClusterDescription &description) {
    UMD_ASSERT(yaml["ethernet_connections"].IsSequence(), error::RuntimeError, "Invalid YAML");

    for (YAML::Node &connected_endpoints : yaml["ethernet_connections"].as<std::vector<YAML::Node>>()) {
        UMD_ASSERT(connected_endpoints.IsSequence(), error::RuntimeError, "Invalid YAML");

        std::vector<YAML::Node> endpoints = connected_endpoints.as<std::vector<YAML::Node>>();
        UMD_ASSERT(
            endpoints.size() <= 3,
            error::RuntimeError,
            "Ethernet connections in YAML should always contain information on connected endpoints and optionally "
            "information on whether "
            "routing is enabled.");

        description.eth_links.push_back(EthLink{
            endpoints.at(0)["chip"].as<int>(),
            endpoints.at(0)["chan"].as<int>(),
            endpoints.at(1)["chip"].as<int>(),
            endpoints.at(1)["chan"].as<int>()});
    }

    if (yaml["ethernet_connections_to_remote_devices"].IsDefined()) {
        for (YAML::Node &connected_endpoints :
             yaml["ethernet_connections_to_remote_devices"].as<std::vector<YAML::Node>>()) {
            UMD_ASSERT(connected_endpoints.IsSequence(), error::RuntimeError, "Invalid YAML");

            std::vector<YAML::Node> endpoints = connected_endpoints.as<std::vector<YAML::Node>>();
            UMD_ASSERT(
                endpoints.size() == 2,
                error::RuntimeError,
                "Remote ethernet connections in YAML should always contain information on connected endpoints and "
                "channels");

            description.remote_eth_links.push_back(RemoteEthLink{
                endpoints.at(0)["chip"].as<ChipId>(),
                endpoints.at(0)["chan"].as<int>(),
                endpoints.at(1)["remote_chip_id"].as<uint64_t>(),
                endpoints.at(1)["chan"].as<int>()});
        }
    }
}

}  // namespace

void ClusterDescriptor::merge_cluster_ids() {
    utils::DisjointSet<ChipId> chip_sets;
    for (const auto &[chip, _] : chip_locations) {
        chip_sets.add_item(chip);
        log_trace(LogUMD, "Adding chip {} to disjoint set", chip);
    }

    for (const auto &[chip, chan_to_chip_chan_map] : ethernet_connections) {
        for (const auto &[chan, dest_chip_chan_tuple] : chan_to_chip_chan_map) {
            chip_sets.merge(chip, std::get<0>(dest_chip_chan_tuple));
            log_trace(LogUMD, "Merging chip {} and chip {}", chip, std::get<0>(dest_chip_chan_tuple));
        }
    }

    for (const auto &[chip, chip_eth_coords] : chip_locations) {
        chip_locations[chip].cluster_id = chip_sets.get_set(chip);
        log_trace(LogUMD, "Chip {} belongs to cluster {}", chip, chip_sets.get_set(chip));
    }
}

namespace {

void load_chips_from_connectivity_descriptor(const YAML::Node &yaml, ClusterDescription &description) {
    for (YAML::const_iterator node = yaml["arch"].begin(); node != yaml["arch"].end(); ++node) {
        description.chips[node->first.as<ChipId>()].arch = tt::arch_from_str(node->second.as<std::string>());
    }

    for (YAML::const_iterator node = yaml["chips"].begin(); node != yaml["chips"].end(); ++node) {
        ChipId chip_id = node->first.as<int>();
        std::vector<int> chip_rack_coords = node->second.as<std::vector<int>>();
        UMD_ASSERT(
            chip_rack_coords.size() == 4, error::RuntimeError, "Galaxy (x, y, rack, shelf) coords must be size 4");
        described_chip(description, chip_id).eth_coord = EthCoord{
            chip_id, chip_rack_coords.at(0), chip_rack_coords.at(1), chip_rack_coords.at(2), chip_rack_coords.at(3)};
    }

    for (const auto &chip : yaml["chips_with_mmio"]) {
        if (chip.IsMap()) {
            const auto &chip_map = chip.as<std::map<ChipId, ChipId>>();
            const auto &chips = chip_map.begin();
            described_chip(description, chips->first).mmio_device_id = chips->second;
        } else {
            const auto &chip_val = chip.as<int>();
            described_chip(description, chip_val).mmio_device_id = chip_val;
        }
    }

    if (yaml["boards"]) {
        YAML::Node boardsNode = yaml["boards"];
        if (!boardsNode || !boardsNode.IsSequence()) {
            UMD_THROW(error::RuntimeError, "Invalid or missing 'boards' node.");
        }

        for (const auto &boardEntry : boardsNode) {
            if (!boardEntry.IsSequence() || boardEntry.size() != 3) {
                UMD_THROW(error::RuntimeError, "Each board entry should be a sequence of 3 maps.");
            }

            uint64_t board_id = boardEntry[0]["board_id"].as<std::uint64_t>();
            const std::string &board_type_str = boardEntry[1]["board_type"].as<std::string>();
            // A board UMD has no support for is described as custom_board, so any other unrecognized string is a
            // mistake in the descriptor rather than a custom board.
            if (board_type_name_map.count(to_lower(board_type_str)) == 0) {
                UMD_THROW(
                    error::RuntimeError,
                    fmt::format("Unknown board type '{}' for board id {}.", board_type_str, board_id));
            }
            BoardType board_type = board_type_from_string(board_type_str);

            for (const auto &chip_node : boardEntry[2]["chips"]) {
                const ChipId chip_id = chip_node.as<ChipId>();
                ChipDescription &chip = described_chip(description, chip_id);
                if (chip.board_id.has_value() && *chip.board_id != board_id) {
                    UMD_THROW(
                        error::RuntimeError,
                        fmt::format("Chip {} is already mapped to board {:#x}", chip_id, *chip.board_id));
                }
                chip.board_id = board_id;
                chip.board_type = board_type;
            }
        }
    }

    // Without this section the factory gives the chips placeholder ids.
    if (yaml["chip_unique_ids"]) {
        for (const auto &[chip, unique_id] : yaml["chip_unique_ids"].as<std::map<int, uint64_t>>()) {
            described_chip(description, chip).unique_id = unique_id;
        }
    }

    if (yaml["chip_to_bus_id"]) {
        for (const auto &chip_bus_id : yaml["chip_to_bus_id"].as<std::map<int, std::string>>()) {
            auto &chip = chip_bus_id.first;
            std::string bus_str = chip_bus_id.second;

            // Enforce '0x' prefix.
            if (bus_str.substr(0, 2) != "0x") {
                UMD_THROW(
                    error::RuntimeError,
                    fmt::format("Bus string without 0x prefix for chip {}: \"{}\"", chip, bus_str));
            }
            bus_str = bus_str.substr(2);

            described_chip(description, chip).pci_bus_id = static_cast<uint16_t>(std::stoul(bus_str, nullptr, 16));
        }
    }

    if (yaml["asic_locations"]) {
        for (const auto &[chip, asic_location] : yaml["asic_locations"].as<std::map<int, uint64_t>>()) {
            described_chip(description, chip).asic_location = static_cast<uint8_t>(asic_location);
        }
    }

    if (yaml["chip_extended_board_ids"]) {
        for (const auto &[chip, extended_board_id] : yaml["chip_extended_board_ids"].as<std::map<int, std::string>>()) {
            described_chip(description, chip).extended_board_id = extended_board_id;
        }
    }

    if (yaml["chip_pci_bdfs"]) {
        for (const auto &[chip, bdf] : yaml["chip_pci_bdfs"].as<std::map<int, std::string>>()) {
            described_chip(description, chip).pci_bdf = bdf;
        }
    }

    // A null lane count, like a missing section, means the count is unknown.
    if (yaml["chip_pcie_lane_counts"]) {
        for (const auto &[chip, lane_count] : yaml["chip_pcie_lane_counts"].as<std::map<int, YAML::Node>>()) {
            if (!lane_count.IsNull()) {
                described_chip(description, chip).pcie_lane_count = lane_count.as<uint32_t>();
            }
        }
    }
}

void load_harvesting_information(const YAML::Node &yaml, ClusterDescription &description) {
    if (yaml["harvesting"]) {
        for (const auto &chip_node : yaml["harvesting"].as<std::map<int, YAML::Node>>()) {
            ChipDescription &chip = described_chip(description, chip_node.first);
            auto harvesting_info = chip_node.second;
            chip.noc_translation_enabled = harvesting_info["noc_translation"].as<bool>();

            HarvestingMasks &harvesting = chip.harvesting_masks;

            harvesting.tensix_harvesting_mask = harvesting_info["harvest_mask"].as<std::uint32_t>();

            if (harvesting_info["dram_harvesting_mask"].IsDefined()) {
                harvesting.dram_harvesting_mask = harvesting_info["dram_harvesting_mask"].as<std::uint32_t>();
            }

            if (harvesting_info["eth_harvesting_mask"].IsDefined()) {
                harvesting.eth_harvesting_mask = harvesting_info["eth_harvesting_mask"].as<std::uint32_t>();
            }

            if (harvesting_info["pcie_harvesting_mask"].IsDefined()) {
                harvesting.pcie_harvesting_mask = harvesting_info["pcie_harvesting_mask"].as<std::uint32_t>();
            }

            if (harvesting_info["l2cpu_harvesting_mask"].IsDefined()) {
                harvesting.l2cpu_harvesting_mask = harvesting_info["l2cpu_harvesting_mask"].as<std::uint32_t>();
            }
        }
    }
}

// The YAML doesn't list channel states, so every unharvested channel is idle unless a link uses it.
void fill_eth_channel_states(ClusterDescription &description) {
    for (auto &[chip_id, chip] : description.chips) {
        const auto num_harvested_channels =
            static_cast<uint32_t>(CoordinateManager::get_num_harvested(chip.harvesting_masks.eth_harvesting_mask));
        const uint32_t num_channels =
            create_architecture_implementation(chip.arch)->get_num_eth_channels() - num_harvested_channels;
        for (uint32_t i = 0; i < num_channels; i++) {
            chip.idle_eth_channels.insert(i);
        }
    }

    auto mark_active = [&description](ChipId chip_id, EthernetChannel channel) {
        ChipDescription &chip = described_chip(description, chip_id);
        chip.active_eth_channels.insert(channel);
        chip.idle_eth_channels.erase(channel);
    };
    for (const EthLink &link : description.eth_links) {
        mark_active(link.chip_a, link.channel_a);
        mark_active(link.chip_b, link.channel_b);
    }
    for (const RemoteEthLink &link : description.remote_eth_links) {
        mark_active(link.chip, link.channel);
    }
}

IODeviceType parse_io_device_type(const std::string &name) {
    for (const auto &[type, type_name] : DeviceTypeToString) {
        // UNDEFINED is not a real device type, so a descriptor naming it is as invalid as an unknown name.
        if (type != IODeviceType::UNDEFINED && type_name == name) {
            return type;
        }
    }
    UMD_THROW(error::RuntimeError, fmt::format("Unknown io_device_type '{}' in the cluster descriptor YAML.", name));
}

ClusterDescription parse_cluster_description_yaml(const std::string &cluster_descriptor_file_content) {
    ClusterDescription description;

    YAML::Node yaml = YAML::Load(cluster_descriptor_file_content);

    // Optional, and absent from every descriptor written before the field existed.
    if (yaml["cluster_id"].IsDefined()) {
        std::string cluster_id = yaml["cluster_id"].as<std::string>();
        utils::validate_cluster_id(cluster_id, "the cluster descriptor YAML");
        description.cluster_id = std::move(cluster_id);
    }

    // Optional: descriptors without it describe PCIe devices.
    if (yaml["io_device_type"].IsDefined()) {
        description.io_device_type = parse_io_device_type(yaml["io_device_type"].as<std::string>());
    }

    load_chips_from_connectivity_descriptor(yaml, description);
    load_harvesting_information(yaml, description);
    load_ethernet_connections_from_connectivity_descriptor(yaml, description);
    fill_eth_channel_states(description);

    return description;
}

}  // namespace

std::unique_ptr<ClusterDescriptor> ClusterDescriptor::create_from_yaml_content(
    const std::string &cluster_descriptor_file_content) {
    return create_cluster_descriptor(parse_cluster_description_yaml(cluster_descriptor_file_content));
}

ClusterDescription load_cluster_description_yaml(const std::filesystem::path &path) {
    std::ifstream fdesc(path);
    if (fdesc.fail()) {
        UMD_THROW(
            error::RuntimeError, fmt::format("Cluster descriptor file does not exist at path: {}", path.string()));
    }
    std::stringstream buffer;
    buffer << fdesc.rdbuf();
    return parse_cluster_description_yaml(buffer.str());
}

void ClusterDescriptor::fill_chips_grouped_by_closest_mmio() {
    for (const auto &chip : this->all_chips) {
        if (this->is_chip_mmio_capable(chip)) {
            this->chips_grouped_by_closest_mmio[chip].insert(chip);
            continue;
        }
        // TODO: This is to handle the case when we are not using ETH coordinates and have remote chip.
        // Obviously, we have to figure out how to handle these cases in general in the future.
        if (this->chip_locations.empty()) {
            continue;
        }
        ChipId closest_mmio_chip = get_closest_mmio_capable_chip(chip);
        this->chips_grouped_by_closest_mmio[closest_mmio_chip].insert(chip);
    }
}

const std::unordered_map<ChipId, std::unordered_map<EthernetChannel, std::tuple<ChipId, EthernetChannel>>> &
ClusterDescriptor::get_ethernet_connections() const {
    return ethernet_connections;
}

const std::unordered_map<ChipId, std::unordered_map<EthernetChannel, std::tuple<uint64_t, EthernetChannel>>> &
ClusterDescriptor::get_ethernet_connections_to_remote_devices() const {
    return this->ethernet_connections_to_remote_devices;
}

EthCoord ClusterDescriptor::get_chip_location(const ChipId chip) const {
    if (chip_locations.find(chip) == chip_locations.end()) {
        return {0, 0, 0, 0};
    }
    return chip_locations.at(chip);
}

const std::unordered_map<ChipId, EthCoord> &ClusterDescriptor::get_chip_locations() const { return chip_locations; }

// Note: this API works only for Wormhole 6U galaxy at the moment.
// TODO: implement this for Blackhole and old Wormhole configurations.
const std::unordered_map<ChipId, uint64_t> &ClusterDescriptor::get_chip_unique_ids() const { return chip_unique_ids; }

bool ClusterDescriptor::has_authentic_chip_unique_ids() const { return authentic_chip_unique_ids; }

// Return map, but filter by enabled active chips.
const std::unordered_map<ChipId, ChipId> &ClusterDescriptor::get_chips_with_mmio() const { return chips_with_mmio; }

const std::unordered_set<ChipId> &ClusterDescriptor::get_all_chips() const { return this->all_chips; }

std::vector<ChipId> ClusterDescriptor::get_chips_local_first(const std::unordered_set<ChipId> &chips) const {
    std::vector<ChipId> chips_local_first;
    for (const auto &chip : chips) {
        UMD_ASSERT(
            this->all_chips.find(chip) != this->all_chips.end(),
            error::RuntimeError,
            fmt::format("Chip {} not found in cluster descriptor.", chip));
    }
    for (const auto &chip : chips) {
        if (is_chip_mmio_capable(chip)) {
            chips_local_first.push_back(chip);
        }
    }
    for (const auto &chip : chips) {
        if (is_chip_remote(chip)) {
            chips_local_first.push_back(chip);
        }
    }
    return chips_local_first;
}

const std::unordered_map<ChipId, bool> &ClusterDescriptor::get_noc_translation_table_en() const {
    return noc_translation_enabled;
}

std::size_t ClusterDescriptor::get_number_of_chips() const { return this->all_chips.size(); }

BoardType ClusterDescriptor::get_board_type(ChipId chip_id) const {
    UMD_ASSERT(
        chip_board_type.find(chip_id) != chip_board_type.end(),
        error::RuntimeError,
        fmt::format("Chip {} does not have a board type in the cluster descriptor", chip_id));
    return chip_board_type.at(chip_id);
}

tt::ARCH ClusterDescriptor::get_arch() const {
    const std::unordered_set<ChipId> &chips = get_all_chips();
    if (chips.empty()) {
        UMD_THROW(error::RuntimeError, "Unable to determine architecture because no chips were detected.");
    }

    // We already validated that all chips have the same arch.
    tt::ARCH arch = get_arch(*chips.begin());
    if (arch == tt::ARCH::Invalid) {
        UMD_THROW(error::RuntimeError, fmt::format("Chip {} has invalid architecture.", *chips.begin()));
    }
    return arch;
}

tt::ARCH ClusterDescriptor::get_arch(ChipId chip_id) const {
    UMD_ASSERT(
        chip_arch.find(chip_id) != chip_arch.end(),
        error::RuntimeError,
        fmt::format("Chip {} does not have an architecture in the cluster descriptor", chip_id));
    return chip_arch.at(chip_id);
}

const std::unordered_map<ChipId, std::unordered_set<ChipId>> &ClusterDescriptor::get_chips_grouped_by_closest_mmio()
    const {
    return chips_grouped_by_closest_mmio;
}

std::string ClusterDescriptor::serialize() const {
    YAML::Emitter out;

    out << YAML::BeginMap;

    // First in the map because it names the whole descriptor. Omitted when unset, so descriptors
    // that never had a cluster id serialize byte-identically to before.
    if (cluster_id.has_value()) {
        out << YAML::Key << "cluster_id" << YAML::Value << cluster_id.value();
    }

    out << YAML::Key << "arch" << YAML::Value << YAML::BeginMap;
    std::map<ChipId, tt::ARCH> chip_arch_map = std::map<ChipId, tt::ARCH>(chip_arch.begin(), chip_arch.end());
    for (const auto &[chip_id, arch] : chip_arch_map) {
        out << YAML::Key << chip_id << YAML::Value << tt::arch_to_str(arch);
    }
    out << YAML::EndMap;

    out << YAML::Key << "chips" << YAML::Value << YAML::BeginMap;
    std::map<ChipId, EthCoord> chip_locations_map =
        std::map<ChipId, EthCoord>(chip_locations.begin(), chip_locations.end());
    for (const auto &[chip_id, chip_location] : chip_locations_map) {
        out << YAML::Key << chip_id << YAML::Value << YAML::BeginSeq << chip_location.x << chip_location.y
            << chip_location.rack << chip_location.shelf << YAML::EndSeq;
    }
    out << YAML::EndMap;

    out << YAML::Key << "chip_unique_ids" << YAML::Value << YAML::BeginMap;
    for (const auto &[chip_id, unique_id] : chip_unique_ids) {
        out << YAML::Key << chip_id << YAML::Value << unique_id;
    }
    out << YAML::EndMap;

    out << YAML::Key << "ethernet_connections" << YAML::Value << YAML::BeginSeq;
    std::set<std::pair<std::pair<ChipId, int>, std::pair<ChipId, int>>> all_connections;
    for (const auto &[src_chip, channels] : ethernet_connections) {
        for (const auto &[src_chan, dest] : channels) {
            auto [dest_chip, dest_chan] = dest;
            all_connections.insert(
                std::make_pair(std::make_pair(src_chip, src_chan), std::make_pair(dest_chip, dest_chan)));
        }
    }
    std::set<std::pair<ChipId, int>> serialized_connections;
    for (const auto &[src, dest] : all_connections) {
        auto [src_chip, src_chan] = src;
        if (serialized_connections.find({src_chip, src_chan}) != serialized_connections.end()) {
            continue;
        }
        auto [dest_chip, dest_chan] = dest;
        serialized_connections.insert({dest_chip, dest_chan});
        out << YAML::BeginSeq;
        out << YAML::BeginMap << YAML::Key << "chip" << YAML::Value << src_chip << YAML::Key << "chan" << YAML::Value
            << src_chan << YAML::EndMap;
        out << YAML::BeginMap << YAML::Key << "chip" << YAML::Value << dest_chip << YAML::Key << "chan" << YAML::Value
            << dest_chan << YAML::EndMap;
        out << YAML::EndSeq;
    }
    out << YAML::EndSeq;

    out << YAML::Key << "ethernet_connections_to_remote_devices" << YAML::Value << YAML::BeginSeq;
    for (const auto &[src_chip, channels] : ethernet_connections_to_remote_devices) {
        for (const auto &[src_chan, dest] : channels) {
            auto [dest_chip, dest_chan] = dest;
            out << YAML::BeginSeq;
            out << YAML::BeginMap << YAML::Key << "chip" << YAML::Value << src_chip << YAML::Key << "chan"
                << YAML::Value << src_chan << YAML::EndMap;
            out << YAML::BeginMap << YAML::Key << "remote_chip_id" << YAML::Value << dest_chip << YAML::Key << "chan"
                << YAML::Value << dest_chan << YAML::EndMap;
            out << YAML::EndSeq;
        }
    }
    out << YAML::EndSeq;

    out << YAML::Key << "chips_with_mmio" << YAML::Value << YAML::BeginSeq;
    std::map<ChipId, ChipId> chips_with_mmio_map =
        std::map<ChipId, ChipId>(chips_with_mmio.begin(), chips_with_mmio.end());
    for (const auto &chip_with_mmio : chips_with_mmio_map) {
        out << YAML::BeginMap << YAML::Key << chip_with_mmio.first << YAML::Value << chip_with_mmio.second
            << YAML::EndMap;
    }
    out << YAML::EndSeq;

    out << YAML::Key << "io_device_type" << YAML::Value << DeviceTypeToString.at(io_device_type);

    out << YAML::Key << "harvesting" << YAML::Value << YAML::BeginMap;
    std::set<ChipId> all_chips_map = std::set<ChipId>(all_chips.begin(), all_chips.end());
    for (const int &chip : all_chips_map) {
        out << YAML::Key << chip << YAML::Value << YAML::BeginMap;
        out << YAML::Key << "noc_translation" << YAML::Value << noc_translation_enabled.at(chip);
        HarvestingMasks harvesting = get_harvesting_masks(chip);
        out << YAML::Key << "harvest_mask" << YAML::Value << harvesting.tensix_harvesting_mask;
        out << YAML::Key << "dram_harvesting_mask" << YAML::Value << harvesting.dram_harvesting_mask;
        out << YAML::Key << "eth_harvesting_mask" << YAML::Value << harvesting.eth_harvesting_mask;
        out << YAML::Key << "pcie_harvesting_mask" << YAML::Value << harvesting.pcie_harvesting_mask;
        out << YAML::Key << "l2cpu_harvesting_mask" << YAML::Value << harvesting.l2cpu_harvesting_mask;
        out << YAML::EndMap;
    }
    out << YAML::EndMap;

    out << YAML::Key << "chip_to_bus_id" << YAML::Value << YAML::BeginMap;
    std::map<ChipId, uint16_t> sorted_chip_to_bus_id(chip_to_bus_id.begin(), chip_to_bus_id.end());
    for (const auto &[chip, bus_id] : sorted_chip_to_bus_id) {
        std::string hex_bus_id = fmt::format("{:#04x}", bus_id);
        // Add double quotes to ensure value is string to conform to schema.
        // Value needs to be string so the 0x prefix can be enforced.
        out << YAML::Key << chip << YAML::Value << YAML::DoubleQuoted << hex_bus_id;
    }
    out << YAML::EndMap;

    out << YAML::Key << "boards" << YAML::Value << YAML::BeginSeq;
    for (const auto &[board_id, chips] : board_to_chips) {
        out << YAML::BeginSeq;
        out << YAML::BeginMap << YAML::Key << "board_id" << YAML::Value << board_id << YAML::EndMap;
        // The stored board type, not one decoded from board_id: a mock board id does not encode its type, so
        // decoding would hand a reader (e.g. a simulation client) a different board than this descriptor has.
        out << YAML::BeginMap << YAML::Key << "board_type" << YAML::Value
            << board_type_to_string(get_board_type(*chips.begin())) << YAML::EndMap;

        out << YAML::BeginMap << YAML::Key << "chips" << YAML::Value;
        out << YAML::BeginSeq;
        for (const auto &chip_id : chips) {
            out << chip_id;
        }
        out << YAML::EndSeq;
        out << YAML::EndMap;

        out << YAML::EndSeq;
    }
    out << YAML::EndSeq;

    out << YAML::Key << "asic_locations" << YAML::Value << YAML::BeginMap;
    std::map<ChipId, uint8_t> asic_locations_map =
        std::map<ChipId, uint8_t>(asic_locations.begin(), asic_locations.end());
    for (const auto &[chip_id, asic_location] : asic_locations_map) {
        out << YAML::Key << chip_id << YAML::Value << static_cast<int>(asic_location);
    }
    out << YAML::EndMap;

    // Only boards flashed with a 20-digit board ID have one, so descriptors of other systems leave the section out.
    if (!chip_extended_board_ids.empty()) {
        out << YAML::Key << "chip_extended_board_ids" << YAML::Value << YAML::BeginMap;
        const std::map<ChipId, std::string> sorted_extended_board_ids(
            chip_extended_board_ids.begin(), chip_extended_board_ids.end());
        for (const auto &[chip_id, extended_board_id] : sorted_extended_board_ids) {
            // UMD reads the value back as a string either way, but other YAML readers, such as Python's
            // yaml.safe_load, would turn an ID made only of decimal digits into a number and drop leading zeros.
            out << YAML::Key << chip_id << YAML::Value << YAML::DoubleQuoted << extended_board_id;
        }
        out << YAML::EndMap;
    }

    out << YAML::Key << "chip_pci_bdfs" << YAML::Value << YAML::BeginMap;
    std::map<ChipId, std::string> pci_bdfs_map =
        std::map<ChipId, std::string>(chip_pci_bdfs.begin(), chip_pci_bdfs.end());
    for (const auto &[chip_id, bdf] : pci_bdfs_map) {
        out << YAML::Key << chip_id << YAML::Value << bdf;
    }
    out << YAML::EndMap;

    out << YAML::Key << "chip_pcie_lane_counts" << YAML::Value << YAML::BeginMap;
    std::map<ChipId, std::optional<uint32_t>> pcie_lane_counts_map(
        chip_pcie_lane_counts.begin(), chip_pcie_lane_counts.end());
    for (const auto &[chip_id, lane_count] : pcie_lane_counts_map) {
        out << YAML::Key << chip_id << YAML::Value;
        if (lane_count) {
            out << *lane_count;
        } else {
            out << YAML::Null;
        }
    }
    out << YAML::EndMap;

    out << YAML::EndMap;

    return out.c_str();
}

std::filesystem::path ClusterDescriptor::serialize_to_file(const std::filesystem::path &dest_file) const {
    std::filesystem::path file_path = dest_file;
    if (file_path.empty()) {
        file_path = get_default_cluster_descriptor_file_path();
    }
    std::ofstream file(file_path);
    file << serialize();
    file.close();
    return file_path;
}

std::filesystem::path ClusterDescriptor::get_default_cluster_descriptor_file_path() const {
    std::filesystem::path temp_path = std::filesystem::temp_directory_path();
    std::string cluster_path_dir_template = temp_path / "umd_XXXXXX";
    std::filesystem::path cluster_path_dir = mkdtemp(cluster_path_dir_template.data());
    std::filesystem::path cluster_path = cluster_path_dir / "cluster_descriptor.yaml";

    return cluster_path;
}

std::set<uint32_t> ClusterDescriptor::get_active_eth_channels(ChipId chip_id) const {
    auto it = active_eth_channels.find(chip_id);
    if (it == active_eth_channels.end()) {
        return {};
    }

    return it->second;
}

std::set<uint32_t> ClusterDescriptor::get_idle_eth_channels(ChipId chip_id) const {
    auto it = idle_eth_channels.find(chip_id);
    if (it == idle_eth_channels.end()) {
        return {};
    }

    return it->second;
}

HarvestingMasks ClusterDescriptor::get_harvesting_masks(ChipId chip_id) const {
    auto it = harvesting_masks_map.find(chip_id);
    if (it == harvesting_masks_map.end()) {
        return HarvestingMasks{0, 0, 0, 0, 0};
    }
    return it->second;
}

void ClusterDescriptor::add_chip_to_board(ChipId chip_id, uint64_t board_id) {
    if (chip_to_board_id.find(chip_id) != chip_to_board_id.end() && chip_to_board_id[chip_id] != board_id) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format("Chip {} is already mapped to board {:#x}", chip_id, chip_to_board_id[chip_id]));
    }
    chip_to_board_id[chip_id] = board_id;
    board_to_chips[board_id].insert(chip_id);
}

uint64_t ClusterDescriptor::get_board_id_for_chip(const ChipId chip) const {
    auto it = chip_to_board_id.find(chip);
    if (it != chip_to_board_id.end()) {
        return it->second;
    }
    UMD_THROW(error::RuntimeError, fmt::format("Chip to board mapping for chip {} not found.", chip));
}

std::optional<std::string> ClusterDescriptor::get_extended_board_id_for_chip(const ChipId chip) const {
    auto it = chip_extended_board_ids.find(chip);
    if (it == chip_extended_board_ids.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::unordered_set<ChipId> ClusterDescriptor::get_board_chips(const uint64_t board_id) const {
    auto it = board_to_chips.find(board_id);
    if (it != board_to_chips.end()) {
        return it->second;
    }
    UMD_THROW(error::RuntimeError, fmt::format("Board to chips mapping for board {:#x} not found.", board_id));
}

bool ClusterDescriptor::verify_board_info_for_chips(bool check_chip_count) {
    bool board_info_good = true;
    for (const ChipId chip : all_chips) {
        if (!chip_to_board_id.empty() && chip_to_board_id.find(chip) == chip_to_board_id.end()) {
            log_warning(LogUMD, "Chip {} does not have a board ID assigned.", chip);
            board_info_good = false;
        }
    }

    if (check_chip_count) {
        for (const auto &[board_id, chips] : board_to_chips) {
            const BoardType board_type = get_board_type_from_board_id(board_id);
            // An unknown board has no expected chip count to check against.
            if (board_type == BoardType::CUSTOM_BOARD) {
                continue;
            }
            const uint32_t number_chips_from_board = get_number_of_chips_from_board_type(board_type);
            if (chips.size() != number_chips_from_board) {
                log_warning(
                    LogUMD,
                    "Board {:#x} has {} chips, but expected {} chips for board type {}.",
                    board_id,
                    chips.size(),
                    number_chips_from_board,
                    board_type_to_string(board_type));
                board_info_good = false;
            }
        }
    }

    return board_info_good;
}

bool ClusterDescriptor::verify_same_architecture() {
    const std::unordered_set<ChipId> &chips = get_all_chips();
    if (!chips.empty()) {
        tt::ARCH arch = get_arch(*chips.begin());
        if (arch == tt::ARCH::Invalid) {
            UMD_THROW(error::RuntimeError, fmt::format("Chip {} has invalid architecture.", *chips.begin()));
        }
        bool all_same_arch =
            std::all_of(chips.begin(), chips.end(), [&](ChipId chip_id) { return this->get_arch(chip_id) == arch; });
        if (!all_same_arch) {
            UMD_THROW(error::RuntimeError, "Chips with differing architectures detected. This is unsupported.");
        }
    }

    return true;
}

bool ClusterDescriptor::verify_harvesting_information() {
    bool harvesting_info_good = true;

    for (const ChipId chip : all_chips) {
        HarvestingMasks harvesting_masks = get_harvesting_masks(chip);

        const BoardType board_type = get_board_type(chip);
        // An unknown board has no expected harvesting to check against.
        if (board_type == BoardType::CUSTOM_BOARD) {
            continue;
        }

        uint32_t expected_tensix_harvested_units =
            expected_tensix_harvested_units_map.find(board_type) != expected_tensix_harvested_units_map.end()
                ? expected_tensix_harvested_units_map.at(board_type)
                : 0;

        size_t actual_tensix_harvested_units =
            CoordinateManager::get_num_harvested(harvesting_masks.tensix_harvesting_mask);

        if (expected_tensix_harvested_units != actual_tensix_harvested_units) {
            const bool is_fw_older_than_19_5 =
                !fw_bundle_version.has_value() || (fw_bundle_version.value() < FirmwareBundleVersion(19, 5, 0));
            // P150 only: We enabled harvesting since 19.5, so skip warning users if FW is before 19.5 and no tensix
            // harvested.
            const bool p150_fw_before_harvesting =
                board_type == BoardType::P150 && is_fw_older_than_19_5 && actual_tensix_harvested_units == 0;
            if (!p150_fw_before_harvesting) {
                log_warning(
                    LogUMD,
                    "Chip {} has inconsistent Tensix harvesting information between harvest mask and number of "
                    "harvested. "
                    "Board {} expects {} units, but harvest mask indicates {} units.",
                    chip,
                    board_type_to_string(board_type),
                    expected_tensix_harvested_units,
                    actual_tensix_harvested_units);
                harvesting_info_good = false;
            }
        }

        uint32_t expected_dram_harvested_units =
            expected_dram_harvested_units_map.find(board_type) != expected_dram_harvested_units_map.end()
                ? expected_dram_harvested_units_map.at(board_type)
                : 0;
        size_t actual_dram_harvested_units =
            CoordinateManager::get_num_harvested(harvesting_masks.dram_harvesting_mask);

        if (expected_dram_harvested_units != actual_dram_harvested_units) {
            log_warning(
                LogUMD,
                "Chip {} has inconsistent DRAM harvesting information between harvest mask and number of harvested. "
                "Board {} expects {} units, but harvesting mask indicates {} units.",
                chip,
                board_type_to_string(board_type),
                expected_dram_harvested_units,
                actual_dram_harvested_units);
            harvesting_info_good = false;
        }

        uint32_t expected_eth_harvested_units =
            expected_eth_harvested_units_map.find(board_type) != expected_eth_harvested_units_map.end()
                ? expected_eth_harvested_units_map.at(board_type)
                : 0;
        size_t actual_eth_harvested_units = CoordinateManager::get_num_harvested(harvesting_masks.eth_harvesting_mask);

        if (expected_eth_harvested_units != actual_eth_harvested_units) {
            log_warning(
                LogUMD,
                "Chip {} has inconsistent ETH harvesting information between harvest mask and number of harvested. "
                "Board {} expects {} units, but harvesting mask indicates {} units.",
                chip,
                board_type_to_string(board_type),
                expected_eth_harvested_units,
                actual_eth_harvested_units);
            harvesting_info_good = false;
        }
    }

    return harvesting_info_good;
}

bool ClusterDescriptor::verify_cluster_descriptor_info(bool check_board_chip_count, bool check_harvesting_counts) {
    bool cluster_desc_info_good = true;

    cluster_desc_info_good &= verify_board_info_for_chips(check_board_chip_count);

    cluster_desc_info_good &= verify_same_architecture();

    if (check_harvesting_counts) {
        cluster_desc_info_good &= verify_harvesting_information();
    }

    return cluster_desc_info_good;
}

uint8_t ClusterDescriptor::get_asic_location(ChipId chip_id) const {
    auto it = asic_locations.find(chip_id);
    if (it == asic_locations.end()) {
        return 0;
    }
    return it->second;
}

const std::unordered_map<ChipId, std::string> &ClusterDescriptor::get_chip_pci_bdfs() const { return chip_pci_bdfs; }

const std::unordered_map<ChipId, std::optional<uint32_t>> &ClusterDescriptor::get_chip_pcie_lane_counts() const {
    return chip_pcie_lane_counts;
}

IODeviceType ClusterDescriptor::get_io_device_type() const { return io_device_type; }

const std::optional<std::string> &ClusterDescriptor::get_cluster_id() const { return cluster_id; }

uint16_t ClusterDescriptor::get_bus_id(ChipId chip_id) const {
    auto it = chip_to_bus_id.find(chip_id);
    if (it == chip_to_bus_id.end()) {
        return 0;
    }
    return it->second;
}

namespace {

// High nibble of the PCI bus id identifies which UBB tray a chip sits on.
std::optional<uint8_t> ubb_tray_id(const std::array<uint16_t, 4> &tray_bus_ids, const uint16_t bus_id) {
    const uint16_t bus_high = static_cast<uint16_t>(bus_id & 0xF0);
    const auto it = std::find(tray_bus_ids.begin(), tray_bus_ids.end(), bus_high);
    if (it == tray_bus_ids.end()) {
        return std::nullopt;
    }
    return static_cast<uint8_t>(std::distance(tray_bus_ids.begin(), it) + 1);
}

}  // namespace

std::optional<uint8_t> ClusterDescriptor::get_tray_id(ChipId chip_id) const {
    switch (get_board_type(chip_id)) {
        case BoardType::UBB_WORMHOLE:
            return ubb_tray_id(wormhole::UBB_TRAY_BUS_IDS, get_bus_id(chip_id));
        case BoardType::UBB_BLACKHOLE:
        case BoardType::UBB_BLACKHOLE_CF:
            return ubb_tray_id(blackhole::UBB_TRAY_BUS_IDS, get_bus_id(chip_id));
        default:
            return std::nullopt;
    }
}

const std::unordered_map<ChipId, uint16_t> &ClusterDescriptor::get_chip_to_bus_id() const { return chip_to_bus_id; }

}  // namespace tt::umd
