// SPDX-FileCopyrightText: © 2023 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd-workload/cluster.hpp"

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <future>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <tt-logger/tt-logger.hpp>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "simulation/simulation_server_socket.hpp"
#include "tt-umd-utils/internal/tracy.hpp"
#include "tt-umd-workload/chip/local_chip.hpp"
#include "tt-umd-workload/chip/mock_chip.hpp"
#include "tt-umd-workload/chip/remote_chip.hpp"
// Simulation-specific headers -- only needed when TT_UMD_BUILD_SIMULATION is set.
// The code that uses these types is guarded by #ifdef TT_UMD_BUILD_SIMULATION below.
#ifdef TT_UMD_BUILD_SIMULATION
#include "simulation/eth_ipc.hpp"
#include "simulation/rtl_sim_ip_block_layout.hpp"
#include "simulation/rtl_sim_ip_layout_devices.hpp"
#include "simulation/simulator_paths.hpp"
#include "tt-umd/simulation/tt_sim_communicator.hpp"
#include "tt-umd/tt_device/simulation_device_factory.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"
#include "tt-umd/tt_device/tt_sim_tt_device.hpp"
#endif  // TT_UMD_BUILD_SIMULATION
// SWEmuleChip is only referenced inside `#ifdef TT_UMD_BUILD_EMULE`. IWYU
// runs without that flag set so it can't see the use; mark the include to
// stop future IWYU sweeps from deleting it again (see #2536).
#include "io_window/io_window_target.hpp"
#include "tt-umd-workload/chip/sw_emule_chip.hpp"  // IWYU pragma: keep
#include "tt-umd-workload/simulation/simulation_chip.hpp"
#include "tt-umd/cluster_descriptor.hpp"
#include "tt-umd/io_window/io_window.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/simulation/simulation_connector.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/system_memory/host_mem_channels.hpp"
#include "tt-umd/topology/topology_discovery.hpp"
#include "tt-umd/topology/topology_discovery_options.hpp"
#include "tt-umd/tt_device/ethernet_broadcast.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/cluster_types.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt-umd/utils/semver.hpp"

namespace tt::umd {

struct routing_cmd_t {
    uint64_t sys_addr;
    uint32_t data;
    uint32_t flags;
    uint16_t rack;
    uint16_t src_resp_buf_index;
    uint32_t local_buf_index;
    uint8_t src_resp_q_id;
    uint8_t host_mem_txn_id;
    uint16_t padding;
    uint32_t src_addr_tag;  // upper 32-bits of request source address.
};

struct remote_update_ptr_t {
    uint32_t ptr;
    uint32_t pad[3];
};

const SocDescriptor& Cluster::get_soc_descriptor(ChipId chip_id) const {
    return get_chip(chip_id)->get_soc_descriptor();
}

void Cluster::log_device_summary() {
    switch (cluster_desc->get_io_device_type()) {
        case IODeviceType::PCIe:
            log_pci_device_summary();
            break;
        case IODeviceType::JTAG:
            // Currently no specific device logging needed for JTAG.
            break;
        default:
            UMD_THROW(error::RuntimeError, "Unknown device type for logging.");
            break;
    }
}

void Cluster::log_pci_device_summary() {
    if (local_chip_ids_.empty()) {
        return;
    }

    // The IOMMU state is a host property of each PCIe device, so it is read from PCI enumeration. A simulated
    // chip is not enumerated and has no state to report.
    const std::map<int, PciDeviceInfo> pci_devices_info = PCIDevice::enumerate_devices_info();
    auto iommu_enabled = [&](ChipId chip_id) -> std::optional<bool> {
        auto device_info = pci_devices_info.find(chips_.at(chip_id)->get_tt_device()->get_communication_device_id());
        if (device_info == pci_devices_info.end()) {
            return std::nullopt;
        }
        return PCIDevice::detect_iommu(device_info->second);
    };

    const std::optional<bool> first_iommu_state = iommu_enabled(*local_chip_ids_.begin());
    if (!first_iommu_state) {
        return;
    }

    bool expected_iommu_state = *first_iommu_state;
    std::string kmd_version = PCIDevice::read_kmd_version().to_string();

    // Check IOMMU status consistency across all devices.
    bool all_devices_same_iommu_state = true;
    auto iommu_state_str = [](bool enabled) { return enabled ? "enabled" : "disabled"; };

    for (ChipId chip_id : local_chip_ids_) {
        const std::optional<bool> iommu_state = iommu_enabled(chip_id);
        if (!iommu_state) {
            continue;
        }
        bool current_iommu_state = *iommu_state;
        if (current_iommu_state != expected_iommu_state) {
            log_warning(
                LogUMD,
                "IOMMU state mismatch for chip {}: expected {}, got {}",
                chip_id,
                iommu_state_str(expected_iommu_state),
                iommu_state_str(current_iommu_state));
            all_devices_same_iommu_state = false;
        }

        if (!all_devices_same_iommu_state) {
            break;
        }
    }

    if (all_devices_same_iommu_state) {
        log_info(LogUMD, "IOMMU: {}", iommu_state_str(expected_iommu_state));
    }

    log_info(LogUMD, "KMD version: {}", kmd_version);
}

void Cluster::construct_cluster(const uint32_t& num_host_mem_ch_per_mmio_device, const ChipType& chip_type) {
    ZoneScopedC(tracy::Color::DarkGreen);
    // TODO: work on removing this member altogether. Currently assumes all have the same arch.
    arch_name = chips_.empty() ? tt::ARCH::Invalid : chips_.begin()->second->get_soc_descriptor().arch;

    eth_fw_version = cluster_desc->get_cluster_eth_fw_version();

    if (chip_type == ChipType::SILICON) {
        std::vector<int> pci_ids;
        auto mmio_id_map = cluster_desc->get_chips_with_mmio();
        pci_ids.reserve(local_chip_ids_.size());
        for (ChipId local_chip_id : local_chip_ids_) {
            pci_ids.push_back(mmio_id_map.at(local_chip_id));
        }
        log_info(
            LogUMD,
            "Opening local chip ids/{} ids: {}/{} and remote chip ids {}",
            DeviceTypeToString.at(cluster_desc->get_io_device_type()),
            local_chip_ids_,
            pci_ids,
            remote_chip_ids_);
        log_device_summary();
    }

    // Translated coordinates can be used for broadcast headers if NOC translation is enabled.
    use_translated_coords_for_eth_broadcast = true;
    for (const auto& chip : all_chip_ids_) {
        use_translated_coords_for_eth_broadcast &= get_soc_descriptor(chip).noc_translation_enabled;
    }

    // Disable dependency to ethernet firmware for all BH devices and WH devices with all chips having MMIO (e.g. UBB
    // Galaxy, or P300).
    // The ethernet firmware also requires host memory for broadcasting.
    bool use_ethernet_broadcast = chip_type == ChipType::SILICON && arch_name == tt::ARCH::WORMHOLE_B0 &&
                                  !remote_chip_ids_.empty() && num_host_mem_ch_per_mmio_device > 0;
    if (use_ethernet_broadcast) {
        ChipId first_mmio_chip = *local_chip_ids_.begin();
        std::unordered_map<ChipId, ChipId> chip_to_mmio_chip;
        for (const ChipId chip : all_chip_ids_) {
            const EthCoord& eth_coords = cluster_desc->get_chip_locations().at(chip);
            chip_to_mmio_chip[chip] = (eth_coords.rack == 0 && eth_coords.shelf == 0)
                                          ? cluster_desc->get_closest_mmio_capable_chip(chip)
                                          : first_mmio_chip;
        }
        std::unordered_map<ChipId, RemoteCommunication*> mmio_remote_comms;
        for (auto& [chip_id, rc] : remote_communications_) {
            mmio_remote_comms[chip_id] = rc.get();
        }
        ethernet_broadcast_ = std::make_unique<EthernetBroadcast>(
            cluster_desc->get_chip_locations(), chip_to_mmio_chip, mmio_remote_comms);
    }
}

namespace {

// No host memory channels can't back remote transfers, so remote communication treats them as absent.
const HostMemChannels* usable_host_mem_channels(Chip* chip) {
    const HostMemChannels* host_mem_channels = chip->get_host_mem_channels();
    if (host_mem_channels != nullptr && host_mem_channels->get_num_channels() == 0) {
        return nullptr;
    }
    return host_mem_channels;
}

}  // namespace

#ifdef TT_UMD_BUILD_SIMULATION
std::unique_ptr<RemoteChip> Cluster::create_simulation_remote_chip(
    ChipId chip_id,
    ClusterDescriptor* cluster_desc,
    const SocDescriptor& soc_desc,
    std::unique_ptr<TTDevice> remote_tt_device) {
    ChipId gateway_id = cluster_desc->get_closest_mmio_capable_chip(chip_id);
    // Not get_local_chip(): a simulated gateway is a SimulationChip, not a LocalChip.
    Chip* gateway_chip = get_chip(gateway_id);
    if (remote_tt_device == nullptr) {
        // The topology was declared rather than discovered, so the simulated remote chip has no ARC-probed
        // TTDevice: hand its SocDescriptor to the remote TTDevice directly instead of letting init_tt_device
        // construct one.
        auto remote_communication = RemoteCommunication::create_remote_communication(
            gateway_chip->get_tt_device(), cluster_desc->get_chip_location(chip_id));
        remote_communication->set_remote_transfer_ethernet_cores(
            gateway_chip->get_soc_descriptor().get_eth_xy_pairs_for_channels(
                cluster_desc->get_active_eth_channels(gateway_id), CoordSystem::TRANSLATED));
        remote_tt_device = create_simulation_remote_tt_device(std::move(remote_communication), soc_desc);
    }
    if (RemoteCommunication* remote_communication = remote_tt_device->get_remote_communication()) {
        connect_remote_communication_to_gateway(remote_communication);
    }

    ChipInfo chip_info;
    chip_info.noc_translation_enabled = soc_desc.noc_translation_enabled;
    chip_info.harvesting_masks = soc_desc.harvesting_masks;
    chip_info.board_type = cluster_desc->get_board_type(chip_id);
    chip_info.board_id = cluster_desc->get_board_id_for_chip(chip_id);
    chip_info.asic_location = cluster_desc->get_asic_location(chip_id);

    return RemoteChip::create_for_simulation(std::move(remote_tt_device), gateway_chip, chip_info);
}
#endif  // TT_UMD_BUILD_SIMULATION

std::unique_ptr<Chip> Cluster::construct_chip_from_cluster(
    ChipId chip_id,
    const ChipType& chip_type,
    ClusterDescriptor* cluster_desc,
    SocDescriptor& soc_desc,
    int num_host_mem_channels,
    const std::filesystem::path& simulator_directory,
    std::unique_ptr<TTDevice> tt_device) {
    if (chip_type == ChipType::MOCK) {
        return std::make_unique<MockChip>(soc_desc);
    }
    if (chip_type == ChipType::SWEMULE) {
#ifdef TT_UMD_BUILD_EMULE
        // Pass the chip's globally stable unique id (NOT chip_id, which cluster_desc renumbers to
        // 0..N-1 per visible-device subset) so a shared L1 segment can be keyed on it.
        // Only an AUTHENTIC id may name a shared segment. When the descriptor had no
        // chip_unique_ids block it synthesizes them per-process (chip << 32, or the logical id for
        // mock), so two ranks each holding a different physical chip 0 would compute the same key
        // and attach to each other's L1 -- the exact collision the uid is meant to prevent.
        std::optional<uint64_t> chip_uid;
        if (cluster_desc->has_authentic_chip_unique_ids()) {
            const auto& uids = cluster_desc->get_chip_unique_ids();
            auto it = uids.find(chip_id);
            if (it != uids.end()) {
                chip_uid = it->second;  // 0 is a legitimate id here: the key came from the descriptor
            }
        }
        // Whether a missing identity is fatal depends on whether shared backing was requested, and
        // that is emule's business: SWEmuleChip decides. This file stays free of tt-emule headers,
        // because it is compiled in every UMD build and emule is an optional component.
        return std::make_unique<SWEmuleChip>(soc_desc, chip_uid);
#else
        throw std::runtime_error(
            "SWEMULE device is not supported in this build. Set '-DTT_UMD_BUILD_EMULE=ON' during cmake "
            "configuration to enable software emulation device.");
#endif
    }
    if (chip_type == ChipType::SIMULATION) {
#ifdef TT_UMD_BUILD_SIMULATION
        if (tt_device != nullptr && tt_device->is_remote()) {
            // Topology discovery reached this chip over ethernet, so it is driven as a RemoteChip.
            return create_simulation_remote_chip(chip_id, cluster_desc, soc_desc, std::move(tt_device));
        }
        if (tt_device != nullptr) {
            // A device the connector already created (client mode): wrap it rather than building a
            // new backend. Its SoC descriptor was sourced over the socket, so read it back.
            SocDescriptor device_soc = tt_device->get_soc_descriptor();
            return std::make_unique<SimulationChip>(simulator_directory, device_soc, chip_id, std::move(tt_device));
        }
        if (simulator_directory.extension() == ".so" && cluster_desc->is_chip_remote(chip_id)) {
            return create_simulation_remote_chip(chip_id, cluster_desc, soc_desc);
        }
        log_info(LogUMD, "Creating Simulation device");
        // Only MMIO chips are opened on the image; remote ones are reached over its ethernet links.
        return SimulationChip::create(
            simulator_directory, soc_desc, chip_id, cluster_desc->get_chips_with_mmio().size(), num_host_mem_channels);
#else
        UMD_THROW(
            error::RuntimeError,
            "Simulation device is not supported in this build. Set '-DTT_UMD_BUILD_SIMULATION=ON' during cmake "
            "configuration to enable simulation device.");
#endif
    }

    if (cluster_desc->is_chip_mmio_capable(chip_id)) {
        std::unique_ptr<LocalChip> chip;
        chip = LocalChip::create(std::move(tt_device), num_host_mem_channels);

        if (cluster_desc->get_arch(chip_id) == tt::ARCH::WORMHOLE_B0) {
            // Remote transfer currently supported only for wormhole.
            remote_communications_[chip_id] = RemoteCommunication::create_remote_communication(
                chip->get_tt_device(), {0, 0, 0, 0}, usable_host_mem_channels(chip.get()));
            remote_communications_[chip_id]->set_remote_transfer_ethernet_cores(
                chip->get_soc_descriptor().get_eth_xy_pairs_for_channels(
                    cluster_desc->get_active_eth_channels(chip_id), CoordSystem::TRANSLATED));
        }
        return chip;
    } else {
        ChipId gateway_id = cluster_desc->get_closest_mmio_capable_chip(chip_id);
        LocalChip* gateway_chip = get_local_chip(gateway_id);
        if (tt_device != nullptr) {
            if (RemoteCommunication* remote_communication = tt_device->get_remote_communication()) {
                connect_remote_communication_to_gateway(remote_communication);
            }
        }
        return RemoteChip::create(std::move(tt_device), gateway_chip);
    }
}

void Cluster::connect_remote_communication_to_gateway(RemoteCommunication* remote_communication) {
    // The gateway is the MMIO chip the RemoteCommunication talks through. Topology discovery builds it on whichever
    // MMIO chip reached the remote chip first, which need not be the one get_closest_mmio_capable_chip() names.
    for (const ChipId gateway_id : local_chip_ids_) {
        Chip* gateway_chip = get_chip(gateway_id);
        if (gateway_chip->get_tt_device() == remote_communication->get_local_device()) {
            remote_communication->set_host_mem_channels(usable_host_mem_channels(gateway_chip));
            return;
        }
    }
    UMD_THROW(
        error::RuntimeError, "RemoteCommunication talks through a device that is not an MMIO chip of this cluster.");
}

SocDescriptor Cluster::construct_soc_descriptor(
    const std::string& soc_desc_path, ChipId chip_id, ChipType chip_type, ClusterDescriptor* cluster_desc) {
    ZoneScopedC(tracy::Color::DarkGreen);

    bool chip_in_cluster_descriptor =
        cluster_desc->get_all_chips().find(chip_id) != cluster_desc->get_all_chips().end();

    // In case of SILICON chip type, this chip has to exist in the cluster descriptor. But it doesn't have to exist in
    // case of Mock or Simulation chip type.
    if (chip_type == ChipType::SILICON && !chip_in_cluster_descriptor) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format("Chip {} not found in cluster descriptor. Cannot create device.", chip_id));
    }

    ChipInfo chip_info;
    if (chip_in_cluster_descriptor) {
        chip_info.noc_translation_enabled = cluster_desc->get_noc_translation_table_en().at(chip_id);
        chip_info.harvesting_masks = HarvestingMasks{};
        chip_info.harvesting_masks = cluster_desc->get_harvesting_masks(chip_id);
        chip_info.board_type = cluster_desc->get_board_type(chip_id);
        chip_info.asic_location = cluster_desc->get_asic_location(chip_id);
    }

    log_debug(
        LogUMD,
        "Harvesting masks for Chip {}: Tensix: {:#x} DRAM: {:#x} ETH: {:#x} PCIe: {:#x} L2CPU: {:#x}",
        chip_id,
        chip_info.harvesting_masks.tensix_harvesting_mask,
        chip_info.harvesting_masks.dram_harvesting_mask,
        chip_info.harvesting_masks.eth_harvesting_mask,
        chip_info.harvesting_masks.pcie_harvesting_mask,
        chip_info.harvesting_masks.l2cpu_harvesting_mask);

    if (soc_desc_path.empty()) {
        tt::ARCH arch = chip_in_cluster_descriptor ? cluster_desc->get_arch(chip_id) : tt::ARCH::WORMHOLE_B0;

        SocDescriptor soc_descriptor = SocDescriptor(std::make_shared<SocArchDescriptor>(arch), chip_info);
        return soc_descriptor;

    } else {
        SocDescriptor soc_descriptor = SocDescriptor(std::make_shared<SocArchDescriptor>(soc_desc_path), chip_info);

        // In this case, check that the passed soc descriptor architecture doesn't conflate with the one in the cluster
        // descriptor.
        if (chip_in_cluster_descriptor && soc_descriptor.arch != cluster_desc->get_arch(chip_id)) {
            UMD_THROW(
                error::RuntimeError,
                fmt::format(
                    "Passed SOC descriptor has {} architecture, but Chip ID {} has {} architecture.",
                    arch_to_str(soc_descriptor.arch),
                    chip_id,
                    arch_to_str(cluster_desc->get_arch(chip_id))));
        }

        return soc_descriptor;
    }
}

void Cluster::add_chip(const ChipId& chip_id, const ChipType& chip_type, std::unique_ptr<Chip> chip) {
    UMD_ASSERT(
        chips_.find(chip_id) == chips_.end(),
        error::RuntimeError,
        fmt::format("Chip with id {} already exists in cluster. Cannot add another chip with the same id.", chip_id));
    all_chip_ids_.insert(chip_id);
    if (chip_type == ChipType::SWEMULE || cluster_desc->is_chip_mmio_capable(chip_id)) {
        local_chip_ids_.insert(chip_id);
    } else {
        remote_chip_ids_.insert(chip_id);
    }
    chips_.emplace(chip_id, std::move(chip));
}

// Options is intentionally taken by value because it may be mutated when TT_UMD_BUILD_SIMULATION is enabled.
Cluster::Cluster(ClusterOptions options) {
    ZoneScopedNC("Cluster::Cluster", tracy::Color::DarkGreen);
    log_info(LogUMD, "Cluster constructor started.");
    // Store options early so that options_ is populated if the constructor throws.
    // A second assignment at the end captures any mutations made during construction
    // (soc_descriptor_path resolution, num_host_mem_ch_per_mmio_device auto-detect).
    options_ = options;
    std::map<ChipId, std::unique_ptr<TTDevice>> tt_devices;
    switch (options.chip_type) {
        case ChipType::SILICON: {
            if (options.cluster_descriptor != nullptr) {
                UMD_THROW(error::RuntimeError, "Cannot pass a custom ClusterDescriptor for SILICON chip type.");
            }

            auto [desc, devices] = TopologyDiscovery::discover(options.topology_discovery_options);
            cluster_desc = std::move(desc);
            tt_devices = std::move(devices);
            break;
        }
        case ChipType::MOCK:
        case ChipType::SWEMULE:
        case ChipType::SIMULATION: {
#ifdef TT_UMD_BUILD_SIMULATION
            // Client simulation Cluster: simulator_directory is a directory of live host sockets, not
            // a local build. Reconstruct the ClusterDescriptor from the host over the socket, then
            // let the connector attach one client device per socket (populating tt_devices, which the
            // chip loop wraps in SimulationChips).
            if (options.chip_type == ChipType::SIMULATION &&
                SimulationConnector::role_for(options.simulator_directory) == SimulationConnector::Role::Client) {
                SimulationConnectorOptions connector_options;
                connector_options.simulator_directory = options.simulator_directory;
                connector_options.num_host_mem_channels =
                    static_cast<int>(options.num_host_mem_ch_per_mmio_device.value_or(0));
                // The connector attaches one device per live socket and reports the topology the
                // host serves, so the only thing left to do with it here is apply target_devices.
                auto discovered = SimulationConnector::discover(connector_options);
                simulation_connection_ = std::move(discovered.connection);
                tt_devices = std::move(discovered.devices);
                cluster_desc = ClusterDescriptor::create_constrained_cluster_descriptor(
                    discovered.cluster_descriptor.get(), options.target_devices);

                // Every chip the topology names must have a socket-backed device (single-chip today;
                // a multichip host will publish one socket per chip). Fail clearly rather than later
                // trying to build a local backend for a chip that has no socket.
                for (const ChipId reconciled_chip_id : cluster_desc->get_all_chips()) {
                    UMD_ASSERT(
                        tt_devices.count(reconciled_chip_id) != 0,
                        error::RuntimeError,
                        fmt::format(
                            "Cluster descriptor names chip {} but no simulation socket for it was found in {}.",
                            reconciled_chip_id,
                            options.simulator_directory.string()));
                }
                break;
            }
#endif
            if (options.cluster_descriptor == nullptr) {
#ifdef TT_UMD_BUILD_SIMULATION
                // An RTL build with an ip_layout.yaml states its devices: one TTDevice per device of the
                // layout, each on its own socket of one shared simulator run.
                const bool is_rtl_build_with_ip_layout =
                    options.chip_type == ChipType::SIMULATION && options.simulator_directory.extension() != ".so" &&
                    std::filesystem::exists(options.simulator_directory / RtlSimIpBlockLayout::FILE_NAME);
                if (is_rtl_build_with_ip_layout) {
                    const RtlSimIpBlockLayout layout(options.simulator_directory);
                    // The layout's devices in id order; a mock chip stands for the device at its place here.
                    std::vector<IpDeviceId> layout_devices;
                    std::unordered_set<ChipId> mock_chips;
                    for (const auto& [device, access_points] : layout.get_devices()) {
                        mock_chips.insert(static_cast<ChipId>(layout_devices.size()));
                        layout_devices.push_back(device);
                    }
                    const IpDeviceId first_device = layout.get_devices().begin()->first;
                    const tt::ARCH arch = SocDescriptor::get_arch_from_soc_descriptor_path(
                        layout.get_soc_descriptor(first_device).string());

                    // The descriptor picks the devices this process opens (target_devices, else
                    // TT_VISIBLE_DEVICES) and renumbers them from 0. A mock chip's unique id is its
                    // original number, so it maps each chip back to its device.
                    cluster_desc = ClusterDescriptor::create_constrained_cluster_descriptor(
                        ClusterDescriptor::create_mock_cluster(mock_chips, arch, false).get(), options.target_devices);
                    std::map<ChipId, IpDeviceId> ip_devices;
                    for (const auto& [chip_id, unique_id] : cluster_desc->get_chip_unique_ids()) {
                        ip_devices.emplace(chip_id, layout_devices.at(unique_id));
                    }

                    // Serve only this process's devices. Another process may serve the rest of the
                    // layout; TT_UMD_SIMULATOR_LAUNCH=0 leaves launching run.sh to it.
                    const char* launch_env = std::getenv("TT_UMD_SIMULATOR_LAUNCH");
                    const bool launch = launch_env == nullptr || std::string(launch_env) != "0";
                    tt_devices = create_rtl_sim_ip_layout_tt_devices(
                        options.simulator_directory,
                        layout,
                        ip_devices,
                        static_cast<int>(options.num_host_mem_ch_per_mmio_device.value_or(1)),
                        launch);
                    if (options.topology_discovery_options.soc_descriptor_path.empty()) {
                        options.topology_discovery_options.soc_descriptor_path =
                            layout.get_soc_descriptor(first_device).string();
                    }
                    break;
                }

                // A ttsim .so may ship a cluster_descriptor.yaml beside it describing a real (possibly multichip)
                // topology, mirroring the soc_descriptor.yaml convention. When present, use it; otherwise fall
                // through to the mock single-chip descriptor below (unchanged behaviour).
                const bool is_ttsim_build =
                    (options.chip_type == ChipType::SIMULATION && options.simulator_directory.extension() == ".so");
                const std::string cluster_desc_path =
                    is_ttsim_build
                        ? SimulationChip::get_cluster_descriptor_path_from_simulator_path(options.simulator_directory)
                        : "";

                if (is_ttsim_build && std::filesystem::exists(cluster_desc_path)) {
                    // Resolve the simulator's soc_descriptor.yaml as well, so the per-chip SocDescriptors built
                    // below are populated from the simulator-provided data when it ships one (matches the
                    // fallback path's soc_descriptor_path resolution).
                    if (options.topology_discovery_options.soc_descriptor_path.empty()) {
                        options.topology_discovery_options.soc_descriptor_path =
                            find_simulator_soc_descriptor_path(options.simulator_directory);
                    }
                    cluster_desc = ClusterDescriptor::create_constrained_cluster_descriptor(
                        ClusterDescriptor::create_from_yaml(cluster_desc_path).get(), options.target_devices);
                    break;
                }

                // Without a soc_descriptor.yaml the per-chip SocDescriptors are built from the architecture
                // the cluster descriptor records for each chip.
                if (options.topology_discovery_options.soc_descriptor_path.empty() &&
                    options.chip_type == ChipType::SIMULATION) {
                    options.topology_discovery_options.soc_descriptor_path =
                        find_simulator_soc_descriptor_path(options.simulator_directory);
                }

                // Nothing declared this simulator's topology, so ask the simulator: enumerate its chips and
                // walk them the way silicon is walked. Quasar is excluded because TTSim models no ARC or
                // Ethernet for it, so there is no firmware to discover a topology from -- it falls through to
                // the mock descriptor below, as does RTL simulation. Lifting the exclusion is #3404.
                const bool discoverable =
                    is_ttsim_build && get_simulator_arch(options.simulator_directory) != tt::ARCH::QUASAR;
                if (discoverable) {
                    TopologyDiscoveryOptions discovery_options = options.topology_discovery_options;
                    // The auto-detect below cannot run yet -- it reads the descriptor discovery is about
                    // to produce -- and a simulated device sizes its system memory as it is constructed.
                    // So absent an explicit count, discovery builds with a provisional 1, which the grow
                    // after the auto-detect corrects once the descriptor says how many chips each serves.
                    discovery_options.simulation = SimulationDiscoveryOptions{
                        .simulator_path = options.simulator_directory.string(),
                        .num_host_mem_channels = static_cast<int>(options.num_host_mem_ch_per_mmio_device.value_or(1)),
                    };
                    auto [discovered_desc, discovered_devices] = TopologyDiscovery::discover(discovery_options);
                    // discover() answers with a valid, chipless descriptor when it found nothing --
                    // callers and the Python bindings go through it on an empty machine too -- so
                    // the devices, not the pointer, are what say whether this simulator was
                    // discovered at all.
                    UMD_ASSERT(
                        !discovered_devices.empty(),
                        error::RuntimeError,
                        fmt::format(
                            "Discovering simulator {} produced no chips.", options.simulator_directory.string()));
                    // Constrained the same way the descriptor-supplied path is, so target_devices means the
                    // same thing however the topology was obtained.
                    cluster_desc = ClusterDescriptor::create_constrained_cluster_descriptor(
                        discovered_desc.get(), options.target_devices);
                    tt_devices = std::move(discovered_devices);
                    break;
                }
#endif
                // If no custom descriptor is provided, in case of mock or simulation chip type, we create a mock
                // cluster descriptor from passed target devices.
                auto arch = tt::ARCH::WORMHOLE_B0;
#ifdef TT_UMD_BUILD_SIMULATION
                if (options.chip_type == ChipType::SIMULATION) {
                    arch = options.topology_discovery_options.soc_descriptor_path.empty()
                               ? get_simulator_arch(options.simulator_directory)
                               : SocDescriptor::get_arch_from_soc_descriptor_path(
                                     options.topology_discovery_options.soc_descriptor_path);
                }
#endif
                // Noc translation is enabled for mock chips and for ttsim simulation, but disabled for versim/vcs
                // simulation.
                bool is_ttsim_simulation =
                    (options.chip_type == ChipType::SIMULATION && options.simulator_directory.extension() == ".so");
                bool noc_translation_enabled = options.chip_type == ChipType::MOCK ||
                                               options.chip_type == ChipType::SWEMULE || is_ttsim_simulation;
                std::unique_ptr<ClusterDescriptor> temp_full_cluster_desc_ptr =
                    ClusterDescriptor::create_mock_cluster(options.target_devices, arch, noc_translation_enabled);

                cluster_desc = ClusterDescriptor::create_constrained_cluster_descriptor(
                    temp_full_cluster_desc_ptr.get(), options.target_devices);

                break;
            }

            cluster_desc = ClusterDescriptor::create_constrained_cluster_descriptor(
                options.cluster_descriptor, options.target_devices);

            break;
        }
        default:
            UMD_THROW(error::RuntimeError, "Unsupported chip type.");
    }

    if (!options.num_host_mem_ch_per_mmio_device.has_value()) {
        auto grouped_chips = cluster_desc->get_chips_grouped_by_closest_mmio();
        uint32_t max_chips_per_mmio = 0;
        for (const auto& [mmio_device_id, chips] : grouped_chips) {
            max_chips_per_mmio = std::max(max_chips_per_mmio, static_cast<uint32_t>(chips.size()));
        }
        options.num_host_mem_ch_per_mmio_device = std::min(HostMemChannels::MAX_CHANNELS, max_chips_per_mmio);
        log_debug(LogUMD, "Set number of host memory channels to {}.", options.num_host_mem_ch_per_mmio_device.value());
    }

#ifdef TT_UMD_BUILD_SIMULATION
    // Without a SoC descriptor, each chip's descriptor is built from the architecture the cluster
    // descriptor records, which nothing else checks against the image the chips will run on.
    if (options.chip_type == ChipType::SIMULATION && options.topology_discovery_options.soc_descriptor_path.empty() &&
        options.simulator_directory.extension() == ".so") {
        const tt::ARCH image_arch = get_simulator_arch(options.simulator_directory);
        for (const ChipId chip_id : cluster_desc->get_all_chips()) {
            UMD_ASSERT(
                cluster_desc->get_arch(chip_id) == image_arch,
                error::RuntimeError,
                fmt::format(
                    "Cluster descriptor gives chip {} architecture {}, but simulator {} is {}.",
                    chip_id,
                    arch_to_str(cluster_desc->get_arch(chip_id)),
                    options.simulator_directory.string(),
                    arch_to_str(image_arch)));
        }
    }

    // Simulated devices size their system memory as they are constructed, and discovery constructs
    // them before the descriptor that the auto-detect above reads exists. A discovered simulator is
    // not necessarily all-MMIO -- wh_x2 models a second chip reached over ethernet, which groups
    // under chip 0 and so needs a second host channel -- so the provisional count discovery used can
    // be short. Correct it now that the descriptor is known, before any chip is built on top of it.
    // Grow to the cluster-wide count -- the auto-detected value, or the caller's explicit one -- so a
    // reused device ends up with the same channels every other chip is built with.
    for (auto& [device_chip_id, tt_device] : tt_devices) {
        if (auto* sim_device = dynamic_cast<TTSimTTDevice*>(tt_device.get())) {
            sim_device->grow_host_mem_channels(options.num_host_mem_ch_per_mmio_device.value());
        }
    }
#endif

    // Construct all the required chips from the cluster descriptor.
    // A local Blackhole chip is built on its own PCIe device (its sysmem mapping, power-up ARC message
    // and readiness wait touch no other chip, and the lock registry is guarded), so when every chip is local
    // Blackhole silicon they are built at once and added in the usual order. Remote chips go through their
    // gateway and Wormhole chips write shared remote-communication state, so those clusters build one by one.
    {
        const auto chip_order = cluster_desc->get_chips_local_first(cluster_desc->get_all_chips());
        bool parallel = options.chip_type == ChipType::SILICON && chip_order.size() > 1;
        for (const auto& chip_id : chip_order) {
            parallel = parallel && cluster_desc->is_chip_mmio_capable(chip_id) &&
                       cluster_desc->get_arch(chip_id) == tt::ARCH::BLACKHOLE;
        }
        auto build = [&](ChipId chip_id, std::unique_ptr<TTDevice> tt_device) {
            SocDescriptor soc_desc = construct_soc_descriptor(
                options.topology_discovery_options.soc_descriptor_path, chip_id, options.chip_type, cluster_desc.get());
            return construct_chip_from_cluster(
                chip_id,
                options.chip_type,
                cluster_desc.get(),
                soc_desc,
                options.num_host_mem_ch_per_mmio_device.value(),
                options.simulator_directory,
                std::move(tt_device));
        };
        // Reuse TTDevice from topology discovery if available, avoiding duplicate device creation.
        auto take_device = [&](ChipId chip_id) {
            std::unique_ptr<TTDevice> tt_device;
            auto it = tt_devices.find(chip_id);
            if (it != tt_devices.end()) {
                tt_device = std::move(it->second);
                tt_devices.erase(it);
            }
            return tt_device;
        };
        if (parallel) {
            const NocId noc_id = get_selected_noc_id();
            std::vector<std::future<std::unique_ptr<Chip>>> built;
            built.reserve(chip_order.size());
            for (const auto& chip_id : chip_order) {
                built.push_back(std::async(
                    std::launch::async, [&build, chip_id, noc_id, dev = take_device(chip_id)]() mutable {
                        NocIdSwitcher noc(noc_id);
                        return build(chip_id, std::move(dev));
                    }));
            }
            // Wait for every chip before adding any, so a failure leaves no thread still building.
            std::vector<std::unique_ptr<Chip>> chips;
            std::exception_ptr error;
            for (auto& f : built) {
                try {
                    chips.push_back(f.get());
                } catch (...) {
                    chips.emplace_back();
                    error = error ? error : std::current_exception();
                }
            }
            if (error) {
                std::rethrow_exception(error);
            }
            size_t i = 0;
            for (const auto& chip_id : chip_order) {
                add_chip(chip_id, options.chip_type, std::move(chips[i++]));
            }
        } else {
            for (const auto& chip_id : chip_order) {
                add_chip(chip_id, options.chip_type, build(chip_id, take_device(chip_id)));
            }
        }
    }

#ifdef TT_UMD_BUILD_SIMULATION
    // -------------------------------------------------------------------
    // Multichip eth-MAC wiring pre-pass.
    // For SIMULATION ChipType with multichip-aware libttsim, populate the virtual
    // switch routing table. Cross-rank links use a separate, explicitly owned
    // FD transport after the peers complete their startup handshake.
    // -------------------------------------------------------------------
    if (options.chip_type == ChipType::SIMULATION && options.simulator_directory.extension() == ".so") {
        // Walk chips_ and return the TTSimCommunicator for a given chip.
        auto get_comm = [&](ChipId cid) -> tt::umd::TTSimCommunicator* {
            auto it = chips_.find(cid);
            if (it == chips_.end()) {
                return nullptr;
            }
            auto* sim_chip = dynamic_cast<tt::umd::SimulationChip*>(it->second.get());
            if (!sim_chip) {
                return nullptr;
            }
            auto* sim_tt = dynamic_cast<tt::umd::TTSimTTDevice*>(sim_chip->get_tt_device());
            return sim_tt ? sim_tt->get_communicator() : nullptr;
        };
        // Deterministic per-(chip, channel) MAC: top byte is OUI, next byte
        // encodes chip_id, bottom byte encodes channel.
        auto eth_sim_mac = [](ChipId cid, int chan) -> uint64_t {
            UMD_ASSERT(
                cid <= 0xFF && chan <= 0xFF,
                error::RuntimeError,
                fmt::format("MAC encoding overflow: chip_id {} channel {}", cid, chan));
            return 0x021E52000000ULL | (uint64_t(cid & 0xFF) << 8) | uint64_t(chan & 0xFF);
        };
        // Reset the virtual switch once (singleton, process-global state).
        if (!chips_.empty()) {
            ChipId first_chip_id = cluster_desc->get_chips_local_first(cluster_desc->get_all_chips()).front();
            if (auto* first_chip_comm = get_comm(first_chip_id)) {
                first_chip_comm->switch_reset();
            }
        }

        // For every connected eth pair (chip_a:chan_a <-> chip_b:chan_b),
        // register MACs and peer handles.  Process each undirected edge once
        // (chip_a < chip_b) to avoid double-registration.
        const auto& eth_conns = cluster_desc->get_ethernet_connections();
        for (const auto& [chip_a, chan_map] : eth_conns) {
            for (const auto& [chan_a, remote] : chan_map) {
                ChipId chip_b = std::get<0>(remote);
                int chan_b = std::get<1>(remote);
                if (chip_a >= chip_b) {
                    continue;
                }
                auto* comm_a = get_comm(chip_a);
                auto* comm_b = get_comm(chip_b);
                if (!comm_a || !comm_b) {
                    continue;
                }
                uint64_t mac_a = eth_sim_mac(chip_a, chan_a);
                uint64_t mac_b = eth_sim_mac(chip_b, chan_b);
                comm_a->register_eth_endpoint(uint32_t(chan_a), mac_a);
                comm_b->register_eth_endpoint(uint32_t(chan_b), mac_b);
                // Wire bidirectional peer info for source-aware routing (BH BCAST/MCAST MAC).
                comm_a->register_peer(uint32_t(chan_a), comm_b->get_dev_handle(), uint32_t(chan_b));
                comm_b->register_peer(uint32_t(chan_b), comm_a->get_dev_handle(), uint32_t(chan_a));
                log_info(
                    tt::LogEmulationDriver,
                    "TTSim eth: {}:ch{} mac={:#014x}  <->  {}:ch{} mac={:#014x}",
                    chip_a,
                    chan_a,
                    mac_a,
                    chip_b,
                    chan_b,
                    mac_b);
            }
        }

        const auto& remote_conns = cluster_desc->get_ethernet_connections_to_remote_devices();
        const bool has_remote_links = std::any_of(
            remote_conns.begin(), remote_conns.end(), [](const auto& entry) { return !entry.second.empty(); });
        if (has_remote_links) {
            const auto& chip_uids = cluster_desc->get_chip_unique_ids();
            UMD_ASSERT(
                cluster_desc->has_authentic_chip_unique_ids(),
                error::RuntimeError,
                "Cross-rank Ethernet requires authentic, globally consistent chip_unique_ids");
            const char* session = std::getenv("TT_SIM_ETH_IPC_DIR");
            UMD_ASSERT(
                session && session[0] != '\0',
                error::RuntimeError,
                "Cross-rank Ethernet requires TT_SIM_ETH_IPC_DIR: a launcher-created private directory shared by this "
                "job");

            struct PendingFdLink {
                TTSimCommunicator* comm;
                uint32_t channel;
                uint64_t uid;
                uint64_t peer_uid;
                uint32_t peer_channel;
                std::unique_ptr<EthIpcEndpoint> endpoint;
            };

            std::vector<PendingFdLink> links;
            std::set<uint64_t> unique_ids;
            for (const auto& [chip, uid] : chip_uids) {
                UMD_ASSERT(unique_ids.insert(uid).second, error::RuntimeError, "Duplicate chip_unique_id in topology");
            }
            // Validate the whole topology and ABI before opening any resources.
            std::set<std::pair<uint64_t, uint32_t>> peers;
            for (const auto& [local_chip, channel_map] : remote_conns) {
                auto uid = chip_uids.find(local_chip);
                auto* comm = get_comm(local_chip);
                UMD_ASSERT(
                    uid != chip_uids.end() && comm,
                    error::RuntimeError,
                    "Missing local cross-rank chip identity/device");
                UMD_ASSERT(
                    comm->supports_eth_link_fd(),
                    error::RuntimeError,
                    "Simulator architecture/mode lacks checked Ethernet FD attach/detach support");
                for (const auto& [channel, remote] : channel_map) {
                    const auto [peer_uid, peer_channel] = remote;
                    UMD_ASSERT(
                        channel >= 0 && channel < get_soc_descriptor(local_chip).get_num_eth_channels() &&
                            peer_channel >= 0 &&
                            static_cast<uint32_t>(peer_channel) < get_soc_descriptor(local_chip).get_num_eth_channels(),
                        error::RuntimeError,
                        "Invalid cross-rank Ethernet channel");
                    UMD_ASSERT(
                        unique_ids.count(peer_uid) == 0,
                        error::RuntimeError,
                        "Cross-rank endpoint refers to a locally described chip");
                    UMD_ASSERT(
                        peers.emplace(peer_uid, static_cast<uint32_t>(peer_channel)).second,
                        error::RuntimeError,
                        "Duplicate remote Ethernet endpoint");
                    const auto local_connections = eth_conns.find(local_chip);
                    UMD_ASSERT(
                        local_connections == eth_conns.end() || local_connections->second.count(channel) == 0,
                        error::RuntimeError,
                        "Ethernet channel has both local and remote peers");
                    links.push_back(
                        {comm,
                         static_cast<uint32_t>(channel),
                         uid->second,
                         peer_uid,
                         static_cast<uint32_t>(peer_channel),
                         nullptr});
                }
            }
            auto fifo_name = [](uint64_t source, uint32_t source_channel, uint64_t dest, uint32_t dest_channel) {
                return "eth_" + std::to_string(source) + "_" + std::to_string(source_channel) + "__" +
                       std::to_string(dest) + "_" + std::to_string(dest_channel) + ".fifo";
            };
            const auto deadline = EthIpcEndpoint::Clock::now() + std::chrono::seconds(120);
            std::vector<EthIpcEndpoint*> endpoints;
            for (auto& link : links) {
                link.endpoint = std::make_unique<EthIpcEndpoint>(
                    session,
                    fifo_name(link.peer_uid, link.peer_channel, link.uid, link.channel),
                    fifo_name(link.uid, link.channel, link.peer_uid, link.peer_channel));
                endpoints.push_back(link.endpoint.get());
            }
            // All receives exist before any rank waits for its peer's receive.
            for (auto& link : links) {
                log_info(tt::LogEmulationDriver, "TTSim Ethernet waiting for {}", link.endpoint->peer_name());
                link.endpoint->connect(deadline);
            }
            EthIpcEndpoint::handshake(endpoints, deadline);
            for (auto& link : links) {
                const uint64_t mac = link.endpoint->reserve_mac(link.uid, link.channel, deadline);
                link.comm->register_eth_endpoint(link.channel, mac);
                link.comm->configure_eth_link_fd(link.channel, std::move(link.endpoint));
            }
        }
    }
#endif  // TT_UMD_BUILD_SIMULATION

#ifdef TT_UMD_BUILD_SIMULATION
    if (options.chip_type == ChipType::SIMULATION) {
        // The client path recorded its connection during discovery, so reaching here without one
        // means this process runs the simulation itself.
        if (!simulation_connection_.has_value()) {
            simulation_connection_ = describe_simulation_host(options.simulator_directory);
        }
        if (options.serve_simulation_devices_over_sockets) {
            serve_simulation_devices_over_sockets(
                options.simulator_directory, options.simulator_server_directory, options.simulation_shutdown_handler);
        }
    }
#endif  // TT_UMD_BUILD_SIMULATION

    construct_cluster(options.num_host_mem_ch_per_mmio_device.value(), options.chip_type);
    // Overwrite with the final (possibly mutated) options: soc_descriptor_path may have been
    // resolved and num_host_mem_ch_per_mmio_device auto-detected above.
    options_ = std::move(options);
    log_info(LogUMD, "Cluster constructor completed.");
}

#ifdef TT_UMD_BUILD_SIMULATION
std::optional<SimulationConnector::Connection> Cluster::get_simulation_connection() const {
    return simulation_connection_;
}

SimulationConnector::Connection Cluster::describe_simulation_host(
    const std::filesystem::path& simulator_directory) const {
    SimulationConnector::Connection connection;
    connection.role = SimulationConnector::Role::Host;
    connection.simulator = simulator_directory;
    // Take the backend and arch from a device rather than re-deriving them from the path, so this
    // reports what was actually built. server_directory and sockets stay empty until (and unless)
    // serve_simulation_devices_over_sockets() fills them.
    bool described = false;
    for (const auto& [chip_id, chip] : chips_) {
        if (auto* sim_device = dynamic_cast<SimulationTTDevice*>(chip->get_tt_device())) {
            connection.backend = sim_device->backend_type();
            connection.arch = sim_device->get_soc_descriptor().arch;
            described = true;
            break;
        }
    }
    // A simulation Cluster with no simulation device is degenerate but legal -- an empty
    // target_devices with no cluster_descriptor.yaml beside the simulator yields zero chips -- so
    // warn instead of asserting. Say so rather than reporting the defaults (TTSim/Invalid) as if
    // they had been read off a device, which is also how a future regression that describes the
    // host before the chips exist would surface.
    if (!described) {
        log_warning(
            LogUMD,
            "Simulation host {} has no simulation device to describe; reporting an unknown backend and "
            "architecture.",
            simulator_directory.string());
    }
    return connection;
}

void Cluster::serve_simulation_devices_over_sockets(
    const std::filesystem::path& simulator_directory,
    const std::filesystem::path& simulator_server_directory,
    const std::function<void()>& shutdown_handler) {
    // A client Cluster skips this: its simulator_directory is a socket directory (not a .so/RTL
    // build), so role_for returns Client. On the host, expose each simulation chip's device on its
    // per-chip socket so a separate client process (a Cluster pointed at the socket directory) can
    // attach and drive it. Each device serves device-memory I/O plus GET_DEVICE_INFO and
    // GET_CLUSTER_DESCRIPTOR (handle_request); create() throws if a live host already holds a chip's
    // socket. The optional shutdown_handler (e.g. from the sim_server tool) is handed to each device
    // so a client's SHUTDOWN can signal the owner to stop.
    if (SimulationConnector::role_for(simulator_directory) != SimulationConnector::Role::Host) {
        return;
    }
    // The constructor describes the host connection before it starts serving, so there is always
    // one to record into here. Asserted rather than guarded, so a future reordering fails loudly
    // instead of quietly serving sockets it never reports.
    UMD_ASSERT(
        simulation_connection_.has_value(),
        error::RuntimeError,
        "Simulation host started serving sockets before its connection was described.");
    // Serve in a dedicated directory -- the caller's, or a fresh one -- so two hosts on the same
    // machine never collide even when they serve the same chip id.
    const std::filesystem::path server_directory = simulator_server_directory.empty()
                                                       ? SimulationServerSocket::allocate_server_directory()
                                                       : simulator_server_directory;
    log_info(LogUMD, "Simulation host serving sockets in {}", server_directory.string());
    // Report where this host serves. When the caller left simulator_server_directory empty the
    // directory was allocated just above, so this is the only way it learns of it -- recorded here
    // rather than per chip, so a host that turns out to have no simulation devices still reports
    // the directory it claimed instead of reading as "not serving".
    simulation_connection_->server_directory = server_directory;
    for (const auto& [chip_id, chip] : chips_) {
        if (auto* sim_device = dynamic_cast<SimulationTTDevice*>(chip->get_tt_device())) {
            const std::filesystem::path socket_path =
                SimulationServerSocket::default_socket_path(server_directory, chip_id);
            // Serve this Cluster's own topology, so a client attaching to any chip sees the cluster
            // this host was built over.
            sim_device->adopt_socket(
                SimulationServerSocket::create(socket_path), cluster_desc->serialize(), shutdown_handler);
            simulation_connection_->sockets.emplace(chip_id, socket_path);
        }
    }
}

// Passthroughs to libttsim_switch_register_fabric_* -- allow tt-metal fabric
// init to wire mock multichip topologies under craq-sim.

void Cluster::register_sim_fabric_endpoint_direction(ChipId chip_id, uint32_t eth_tile_id, uint32_t direction) {
    auto it = chips_.find(chip_id);
    if (it == chips_.end()) {
        return;
    }
    auto* sim_chip = dynamic_cast<SimulationChip*>(it->second.get());
    if (!sim_chip) {
        return;
    }
    auto* sim_tt = dynamic_cast<TTSimTTDevice*>(sim_chip->get_tt_device());
    if (!sim_tt) {
        return;
    }
    if (auto* communicator = sim_tt->get_communicator()) {
        communicator->register_fabric_endpoint_direction(eth_tile_id, direction);
    }
}

void Cluster::register_sim_fabric_node_id(ChipId chip_id, uint32_t mesh_id, uint32_t fabric_chip_id) {
    auto chip_it = chips_.find(chip_id);
    if (chip_it == chips_.end()) {
        return;
    }
    auto* sim_chip = dynamic_cast<SimulationChip*>(chip_it->second.get());
    if (!sim_chip) {
        return;
    }
    auto* sim_tt = dynamic_cast<TTSimTTDevice*>(sim_chip->get_tt_device());
    if (!sim_tt) {
        return;
    }
    if (auto* communicator = sim_tt->get_communicator()) {
        communicator->register_fabric_node_id(mesh_id, fabric_chip_id);
    }
}
#endif  // TT_UMD_BUILD_SIMULATION

void Cluster::configure_active_ethernet_cores_for_mmio_device(
    ChipId mmio_chip, const std::unordered_set<CoreCoord>& active_eth_cores_per_chip) {
    // Remote communication is only set up on architectures that support it (currently Wormhole). On other
    // architectures there is nothing to configure for remote ethernet transfers.
    if (remote_communications_.find(mmio_chip) == remote_communications_.end()) {
        return;
    }
    // The ethernet cores that should be used for remote transfer are set in the RemoteCommunication structure.
    // This structure is used by remote chips. So we need to find all remote chips that use the passed in mmio_chip,
    // and set the active ethernet cores for them.
    for (const auto& remote_chip_id : remote_chip_ids_) {
        if (cluster_desc->get_closest_mmio_capable_chip(remote_chip_id) == mmio_chip) {
            get_remote_chip(remote_chip_id)->set_remote_transfer_ethernet_cores(active_eth_cores_per_chip);
        }
    }
    // Local chips hold communication primitives for broadcasting, so we have to set this up for them as well.
    remote_communications_.at(mmio_chip)->set_remote_transfer_ethernet_cores(
        get_local_chip(mmio_chip)->get_soc_descriptor().translate_coords_to_xy_pair(
            active_eth_cores_per_chip, CoordSystem::TRANSLATED));
}

std::set<ChipId> Cluster::get_target_device_ids() { return all_chip_ids_; }

std::set<ChipId> Cluster::get_target_mmio_device_ids() { return local_chip_ids_; }

std::set<ChipId> Cluster::get_target_remote_device_ids() { return remote_chip_ids_; }

void Cluster::assert_risc_reset() {
    // SW-emule cores have no register backing, so the soft-reset register broadcast would
    // land out of L1; reset is a no-op for emule.
    if (options_.chip_type == ChipType::SWEMULE) {
        return;
    }

    // Workaround for quasar. Broadcast reset is not supported for quasar so we need to
    // loop all chips and issues the reset separately.
    if (arch_name == tt::ARCH::QUASAR) {
        for (const auto& chip : all_chip_ids_) {
            get_chip(chip)->assert_risc_reset(RiscType::ALL);
        }
        return;
    }

    uint32_t reset_reg_value =
        ArchitectureImplementation::create(arch_name)->get_soft_reset_reg_value(RiscType::ALL_TENSIX);
    broadcast_tensix_risc_reset_to_cluster(reset_reg_value);
}

void Cluster::deassert_risc_reset() {
    // SW-emule cores have no register backing, so the soft-reset register broadcast would
    // land out of L1; reset is a no-op for emule.
    if (options_.chip_type == ChipType::SWEMULE) {
        return;
    }

    // Workaround for quasar. Broadcast reset is not supported for quasar so we need to
    // loop all chips and issues the reset separately.
    if (arch_name == tt::ARCH::QUASAR) {
        for (const auto& chip : all_chip_ids_) {
            get_chip(chip)->deassert_risc_reset(RiscType::ALL, false);
        }
        return;
    }

    auto arch_impl = ArchitectureImplementation::create(arch_name);
    uint32_t reset_reg_value = arch_impl->get_soft_reset_reg_value(RiscType::ALL_TENSIX & ~RiscType::BRISC) |
                               arch_impl->get_soft_reset_staggered_start();
    broadcast_tensix_risc_reset_to_cluster(reset_reg_value);
}

RiscType Cluster::get_risc_reset_state(const ChipId chip, const CoreCoord core) {
    return get_chip(chip)->get_risc_reset_state(core);
}

void Cluster::assert_risc_reset(const ChipId chip, const CoreCoord core, const RiscType risc_type) {
    get_chip(chip)->assert_risc_reset(core, risc_type);
}

void Cluster::deassert_risc_reset(
    const ChipId chip, const CoreCoord core, const RiscType risc_type, bool staggered_start) {
    get_chip(chip)->deassert_risc_reset(core, risc_type, staggered_start);
}

ClusterDescriptor* Cluster::get_cluster_description() { return cluster_desc.get(); }

void Cluster::refresh_cluster_description() {
    if (options_.chip_type != ChipType::SILICON) {
        UMD_THROW(error::RuntimeError, "refresh_cluster_description() is only supported for SILICON chip type.");
    }
    if (options_.cluster_descriptor != nullptr) {
        UMD_THROW(
            error::RuntimeError,
            "refresh_cluster_description() is not supported when a custom cluster descriptor was provided.");
    }
    if (!options_.target_devices.empty()) {
        UMD_THROW(
            error::RuntimeError, "refresh_cluster_description() is not supported when target_devices is non-empty.");
    }

    // Build reverse map from unique ID to old chip ID before replacing the descriptor.
    const auto& old_unique_ids = cluster_desc->get_chip_unique_ids();
    std::unordered_map<uint64_t, ChipId> unique_id_to_old_chip_id;
    for (const auto& [chip_id, uid] : old_unique_ids) {
        unique_id_to_old_chip_id[uid] = chip_id;
    }

    auto new_cluster_desc = Cluster::create_cluster_descriptor(
        options_.topology_discovery_options.soc_descriptor_path,
        options_.topology_discovery_options.io_device_type,
        options_.topology_discovery_options);

    // Validate that the same physical chips are present by matching unique IDs.
    const auto& new_unique_ids = new_cluster_desc->get_chip_unique_ids();
    if (new_unique_ids.size() != old_unique_ids.size()) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format(
                "refresh_cluster_description: chip count changed from {} to {}. "
                "Recreate the Cluster to reflect hardware changes.",
                old_unique_ids.size(),
                new_unique_ids.size()));
    }

    for (const auto& [new_chip_id, uid] : new_unique_ids) {
        auto it = unique_id_to_old_chip_id.find(uid);
        if (it == unique_id_to_old_chip_id.end()) {
            UMD_THROW(
                error::RuntimeError,
                fmt::format(
                    "refresh_cluster_description: chip with unique ID 0x{:016x} is present in the new "
                    "cluster descriptor but not in the old one. Recreate the Cluster to reflect hardware changes.",
                    uid));
        }
        if (it->second != new_chip_id) {
            UMD_THROW(
                error::RuntimeError,
                fmt::format(
                    "refresh_cluster_description: chip ID changed from {} to {} (unique ID 0x{:016x}). "
                    "Recreate the Cluster to reflect hardware changes.",
                    it->second,
                    new_chip_id,
                    uid));
        }
    }

    cluster_desc = std::move(new_cluster_desc);
    eth_fw_version = cluster_desc->get_cluster_eth_fw_version();
    if (ethernet_broadcast_) {
        ChipId first_mmio_chip = *local_chip_ids_.begin();
        std::unordered_map<ChipId, ChipId> chip_to_mmio_chip;
        for (const ChipId chip : all_chip_ids_) {
            const EthCoord& eth_coords = cluster_desc->get_chip_locations().at(chip);
            chip_to_mmio_chip[chip] = (eth_coords.rack == 0 && eth_coords.shelf == 0)
                                          ? cluster_desc->get_closest_mmio_capable_chip(chip)
                                          : first_mmio_chip;
        }
        std::unordered_map<ChipId, RemoteCommunication*> mmio_remote_comms;
        for (auto& [chip_id, rc] : remote_communications_) {
            mmio_remote_comms[chip_id] = rc.get();
        }
        ethernet_broadcast_->refresh(cluster_desc->get_chip_locations(), chip_to_mmio_chip, mmio_remote_comms);
    }

    for (const ChipId chip_id : local_chip_ids_) {
        if (cluster_desc->get_arch(chip_id) == tt::ARCH::WORMHOLE_B0) {
            const std::set<uint32_t> active_channels = cluster_desc->get_active_eth_channels(chip_id);
            remote_communications_.at(chip_id)->set_remote_transfer_ethernet_cores(
                get_local_chip(chip_id)->get_soc_descriptor().get_eth_xy_pairs_for_channels(
                    active_channels, CoordSystem::TRANSLATED));
            for (const ChipId remote_chip_id : remote_chip_ids_) {
                if (cluster_desc->get_closest_mmio_capable_chip(remote_chip_id) == chip_id) {
                    get_remote_chip(remote_chip_id)->set_remote_transfer_ethernet_cores(active_channels);
                }
            }
        }
    }
}

std::unique_ptr<IoWindow> Cluster::create_io_window(
    const ChipId chip,
    CoreCoord core_start,
    uint64_t addr,
    HostIoWindowConfig host,
    IoOrdering ordering,
    std::optional<CoreCoord> core_end,
    WindowFlags flags,
    std::optional<NocId> noc) {
    TTDevice* tt_device = get_chip(chip)->get_tt_device();
    if (tt_device == nullptr) {
        // Mock and emulated chips have no device to map.
        return nullptr;
    }
    return tt_device->create_io_window(
        make_io_window_target(get_chip(chip)->get_soc_descriptor(), core_start, addr, noc, core_end, flags),
        host,
        ordering);
}

int Cluster::export_dmabuf(const ChipId chip, const CoreCoord core, uint64_t addr, size_t size, IoOrdering ordering) {
    return get_local_chip(chip)->export_dmabuf(core, addr, size, ordering);
}

std::map<int, int> Cluster::get_clocks() {
    std::map<int, int> clock_freq_map;
    for (auto& chip_id : local_chip_ids_) {
        clock_freq_map.insert({chip_id, chips_.at(chip_id)->get_clock()});
    }
    return clock_freq_map;
}

Cluster::~Cluster() {
    log_info(LogUMD, "Cluster destructor started.");

    if (needs_close_) {
        try {
            close_device();
        } catch (const std::exception& e) {
            log_error(LogUMD, "Exception while closing devices in Cluster destructor: {}", e.what());
        } catch (...) {
            log_error(LogUMD, "Unknown exception while closing devices in Cluster destructor.");
        }
    }

    cluster_desc.reset();
    log_info(LogUMD, "Cluster destructor completed.");
}

void* Cluster::host_dma_address(std::uint64_t offset, ChipId src_device_id, uint16_t channel) const {
    const HostMemChannels* host_mem_channels = get_chip(src_device_id)->get_host_mem_channels();
    void* channel_address = host_mem_channels ? host_mem_channels->get_channel_address(channel) : nullptr;
    if (channel_address != nullptr) {
        return static_cast<std::byte*>(channel_address) + offset;
    } else {
        return nullptr;
    }
}

TTDevice* Cluster::get_tt_device(ChipId device_id) const {
    auto tt_device = get_chip(device_id)->get_tt_device();
    UMD_ASSERT(tt_device != nullptr, error::RuntimeError, fmt::format("TTDevice not found for device: {}", device_id));
    return tt_device;
}

Chip* Cluster::get_chip(ChipId device_id) const {
    auto chip_it = chips_.find(device_id);
    UMD_ASSERT(
        chip_it != chips_.end(), error::RuntimeError, fmt::format("Device id {} not found in cluster.", device_id));
    return chip_it->second.get();
}

LocalChip* Cluster::get_local_chip(ChipId device_id) const {
    UMD_ASSERT(
        local_chip_ids_.find(device_id) != local_chip_ids_.end(),
        error::RuntimeError,
        fmt::format("Device id {} is not a local chip.", device_id));
    return dynamic_cast<LocalChip*>(get_chip(device_id));
}

RemoteChip* Cluster::get_remote_chip(ChipId device_id) const {
    UMD_ASSERT(
        remote_chip_ids_.find(device_id) != remote_chip_ids_.end(),
        error::RuntimeError,
        fmt::format("Device id {} is not a remote chip.", device_id));
    return dynamic_cast<RemoteChip*>(get_chip(device_id));
}

void Cluster::wait_for_non_mmio_flush(const ChipId chip_id) { get_chip(chip_id)->wait_for_non_mmio_flush(); }

void Cluster::wait_for_non_mmio_flush() {
    for (auto& [chip_id, chip] : chips_) {
        chip->wait_for_non_mmio_flush();
    }
    for (auto& [chip_id, remote_comm] : remote_communications_) {
        remote_comm->wait_for_non_mmio_flush();
    }
}

void Cluster::broadcast_write_to_cluster(
    const void* mem_ptr,
    size_t size_in_bytes,
    uint64_t address,
    const std::set<ChipId>& chips_to_exclude,
    std::set<size_t>& rows_to_exclude,
    std::set<size_t>& columns_to_exclude,
    bool use_translated_coords,
    bool is_reg_write) {
    if (!ethernet_broadcast_) {
        // Broadcast not supported. Implement this at the software level as a for loop.
        // Only broadcast to TENSIX and DRAM cores (matching the supported destinations of the ERISC FW
        // broadcast). The row/col exclusion masks are bit positions in NOC0 space when
        // use_translated_coords is false, or in translated space when true.
        for (const auto& chip : all_chip_ids_) {
            if (chips_to_exclude.find(chip) != chips_to_exclude.end()) {
                continue;
            }
            if (use_translated_coords && arch_name == tt::ARCH::WORMHOLE_B0) {
                // Note that DRAM cores on Wormhole are mistakenly still reported as NOC0 even when TRANSLATED
                // coordinates are requested, so we need to manually adjust the exclusion list to include NOC0
                // coordinates of DRAM cores if they're requested in translated space.
                if (columns_to_exclude.find(16) != columns_to_exclude.end()) {
                    columns_to_exclude.insert(0);
                }
                if (columns_to_exclude.find(17) != columns_to_exclude.end()) {
                    columns_to_exclude.insert(5);
                }
            }
            for (const CoreType core_type : {CoreType::TENSIX, CoreType::DRAM}) {
                for (const CoreCoord core : get_soc_descriptor(chip).get_cores(
                         core_type, use_translated_coords ? CoordSystem::TRANSLATED : CoordSystem::NOC0)) {
                    if (columns_to_exclude.find(core.x) == columns_to_exclude.end() &&
                        rows_to_exclude.find(core.y) == rows_to_exclude.end()) {
                        if (is_reg_write) {
                            // Registers go through the uncached path: the CPU may speculatively read a
                            // write-combined mapping, and a read landing in the unmapped space around a register
                            // never completes, which drops the device off PCIe.
                            write_to_device_reg(mem_ptr, static_cast<uint32_t>(size_in_bytes), chip, core, address);
                        } else {
                            write_to_device(mem_ptr, size_in_bytes, chip, core, address);
                        }
                    }
                }
            }
        }
        return;
    }

    ethernet_broadcast_->broadcast_write_to_cluster(
        mem_ptr, size_in_bytes, address, chips_to_exclude, rows_to_exclude, columns_to_exclude, use_translated_coords);
}

void Cluster::write_to_sysmem(
    const void* mem_ptr, std::uint32_t size, uint64_t addr, uint16_t channel, ChipId src_device_id) {
    get_chip(src_device_id)->write_to_sysmem(channel, mem_ptr, addr, size);
}

void Cluster::read_from_sysmem(void* mem_ptr, uint64_t addr, uint16_t channel, uint32_t size, ChipId src_device_id) {
    get_chip(src_device_id)->read_from_sysmem(channel, mem_ptr, addr, size);
}

void Cluster::advance_device_execution(ChipId device_id) { get_chip(device_id)->advance_device_execution(); }

void Cluster::l1_membar(const ChipId chip, const std::unordered_set<CoreCoord>& cores) {
    get_chip(chip)->l1_membar(cores);
}

void Cluster::dram_membar(const ChipId chip, const std::unordered_set<CoreCoord>& cores) {
    get_chip(chip)->dram_membar(cores);
}

void Cluster::dram_membar(const ChipId chip, const std::unordered_set<uint32_t>& channels, uint32_t subchannel) {
    get_chip(chip)->dram_membar(channels, subchannel);
}

void Cluster::write_to_device(
    const void* mem_ptr, size_t size_in_bytes, ChipId chip, CoreCoord core, uint64_t addr, IoOrdering ordering) {
    ZoneScopedC(tracy::Color::Orange);
    get_chip(chip)->write_to_device(core, mem_ptr, addr, size_in_bytes, ordering);
}

void Cluster::write_to_device_reg(
    const void* mem_ptr, uint32_t size_in_bytes, ChipId chip, CoreCoord core, uint64_t addr) {
    get_chip(chip)->write_to_device_reg(core, mem_ptr, addr, size_in_bytes);
}

void Cluster::dma_write_to_device(const void* src, size_t size, ChipId chip, CoreCoord core, uint64_t addr) {
    ZoneScopedC(tracy::Color::MediumPurple);
    get_chip(chip)->dma_write_to_device(src, size, core, addr);
}

void Cluster::dma_read_from_device(void* dst, size_t size, ChipId chip, CoreCoord core, uint64_t addr) {
    ZoneScopedC(tracy::Color::MediumPurple);
    get_chip(chip)->dma_read_from_device(dst, size, core, addr);
}

void Cluster::dma_multicast_write(
    void* src, size_t size, ChipId chip, CoreCoord core_start, CoreCoord core_end, uint64_t addr) {
    ZoneScopedC(tracy::Color::MediumPurple);
    get_chip(chip)->dma_multicast_write(src, size, core_start, core_end, addr);
}

void Cluster::read_from_device(
    void* mem_ptr, ChipId chip, CoreCoord core, uint64_t addr, size_t size, IoOrdering ordering) {
    ZoneScopedC(tracy::Color::Orange);
    get_chip(chip)->read_from_device(core, mem_ptr, addr, size, ordering);
}

void Cluster::read_from_device_reg(void* mem_ptr, ChipId chip, CoreCoord core, uint64_t addr, uint32_t size) {
    get_chip(chip)->read_from_device_reg(core, mem_ptr, addr, size);
}

void Cluster::noc_multicast_write(
    const void* src, size_t size, ChipId chip, CoreCoord core_start, CoreCoord core_end, uint64_t addr) {
    ZoneScopedC(tracy::Color::Orange);
    get_chip(chip)->noc_multicast_write(src, size, core_start, core_end, addr);
}

int Cluster::arc_msg(
    int logical_device_id,
    uint32_t msg_code,
    bool wait_for_done,
    const std::vector<uint32_t>& args,
    const std::chrono::milliseconds timeout_ms,
    uint32_t* return_3,
    uint32_t* return_4) {
    return get_chip(logical_device_id)->arc_msg(msg_code, wait_for_done, args, timeout_ms, return_3, return_4);
}

void Cluster::broadcast_tensix_risc_reset_to_cluster(uint32_t reg_value) {
    if (chips_.empty()) {
        // Nowhere to broadcast to.
        return;
    }

    std::set<ChipId> chips_to_exclude = {};
    std::set<size_t> rows_to_exclude;
    std::set<size_t> columns_to_exclude;
    if (arch_name == tt::ARCH::BLACKHOLE) {
        if (use_translated_coords_for_eth_broadcast) {
            // PCIE and ETH are on these rows in translated space.
            rows_to_exclude = {24, 25};
            // DRAM is on these columns in translated space.
            columns_to_exclude = {17, 18};
        } else {
            rows_to_exclude = {0, 1};
            columns_to_exclude = {0, 8, 9};
        }
    } else if (arch_name == tt::ARCH::WORMHOLE_B0) {
        if (use_translated_coords_for_eth_broadcast) {
            rows_to_exclude = {16, 17};
            columns_to_exclude = {16, 17};
        } else {
            rows_to_exclude = {0, 6};
            columns_to_exclude = {0, 5};
        }
    }
    broadcast_write_to_cluster(
        &reg_value,
        sizeof(uint32_t),
        0xFFB121B0,
        chips_to_exclude,
        rows_to_exclude,
        columns_to_exclude,
        use_translated_coords_for_eth_broadcast,
        /*is_reg_write=*/true);
    // Ensure that reset signal is globally visible.
    wait_for_non_mmio_flush();
}

void Cluster::set_clock_state(DevicePowerState device_state) {
    // Each local Blackhole chip's ARC message goes over its own PCIe device under its own lock, and
    // the AICLK wait polls that chip's telemetry, so all-local Blackhole clusters switch every chip at once.
    bool parallel = options_.chip_type == ChipType::SILICON && chips_.size() > 1;
    for (auto& [_, chip] : chips_) {
        parallel = parallel && chip->is_mmio_capable() && chip->get_tt_device() != nullptr &&
                   chip->get_tt_device()->get_arch() == tt::ARCH::BLACKHOLE;
    }
    if (parallel) {
        const NocId noc_id = get_selected_noc_id();
        std::vector<std::future<void>> done;
        done.reserve(chips_.size());
        for (auto& [_, chip] : chips_) {
            done.push_back(std::async(std::launch::async, [c = chip.get(), device_state, noc_id] {
                NocIdSwitcher noc(noc_id);
                c->set_clock_state(device_state);
            }));
        }
        std::exception_ptr error;
        for (auto& f : done) {
            try {
                f.get();
            } catch (...) {
                error = error ? error : std::current_exception();
            }
        }
        if (error) {
            std::rethrow_exception(error);
        }
        return;
    }
    for (auto& [_, chip] : chips_) {
        // No ttsim chip can service ARC messages, not even the gateway (a SimulationChip, whose is_mmio_capable()
        // is also false), so skip power state transitions for every chip in a simulation cluster. This is
        // deliberately not keyed on remote_chip_ids_: the gateway must be skipped too. Silicon chips are handled
        // over ARC/ethernet as before.
        if (options_.chip_type == ChipType::SIMULATION && !chip->is_mmio_capable()) {
            continue;
        }
        chip->set_clock_state(device_state);
    }
}

void Cluster::deassert_resets_and_set_clock_state() {
    ZoneScopedC(tracy::Color::DarkGreen);
    // Assert tensix resets on all chips in cluster.
    assert_risc_reset();

    for (auto& [_, chip] : chips_) {
        chip->deassert_risc_resets();
    }

    // Set clock state to busy.
    set_clock_state(DevicePowerState::BUSY);
}

void Cluster::start_device(const DeviceParams& device_params) {
    ZoneScopedC(tracy::Color::DarkGreen);
    log_info(LogUMD, "Starting devices in cluster");
    if (device_params.init_device) {
        needs_close_ = true;
        for (auto chip_id : all_chip_ids_) {
            get_chip(chip_id)->start_device(device_params.dram_membar_subchannel);
        }

        deassert_resets_and_set_clock_state();
    }
    log_info(LogUMD, "Starting devices in cluster completed.");
}

void Cluster::close_device() {
    ZoneScopedC(tracy::Color::DarkRed);
    log_info(LogUMD, "Closing devices in cluster");
    // Close remote device first because sending risc reset requires corresponding pcie device to be active.
    for (auto remote_chip_id : remote_chip_ids_) {
        get_chip(remote_chip_id)->close_device();
    }

    for (auto chip_id : local_chip_ids_) {
        get_chip(chip_id)->close_device();
    }
    needs_close_ = false;
    log_info(LogUMD, "Closing devices in cluster completed.");
}

std::size_t Cluster::get_num_host_channels(std::uint32_t device_id) {
    return chips_.at(device_id)->get_num_host_channels();
}

std::size_t Cluster::get_host_channel_size(std::uint32_t device_id, std::uint32_t channel) {
    return chips_.at(device_id)->get_host_channel_size(channel);
}

std::uint32_t Cluster::get_numa_node_for_pcie_device(std::uint32_t device_id) {
    return chips_.at(device_id)->get_numa_node();
}

std::uint64_t Cluster::get_sysmem_window_noc_base(const ChipId chip_id) const {
    // TODO: Should probably be lowered to TTDevice.
    tt::ARCH arch = get_soc_descriptor(chip_id).arch;
    if (arch == tt::ARCH::WORMHOLE_B0) {
        return 0x800000000;
    } else if (arch == tt::ARCH::BLACKHOLE) {
        // Enable 4th ATU window.
        return 1ULL << 60;
    } else {
        return 0;
    }
}

std::uint64_t Cluster::get_pcie_base_addr_from_device(const ChipId chip_id) const {
    return get_sysmem_window_noc_base(chip_id);
}

std::optional<SemVer> Cluster::get_ethernet_firmware_version() const { return eth_fw_version; }

std::optional<FirmwareBundleVersion> Cluster::get_firmware_bundle_version() const { return fw_bundle_version; }

void Cluster::set_barrier_address_params(const BarrierAddressParams& barrier_address_params) {
    for (auto& [_, chip] : chips_) {
        chip->set_barrier_address_params(barrier_address_params);
    }
}

std::unique_ptr<ClusterDescriptor> Cluster::create_cluster_descriptor(
    const std::string& sdesc_path,
    IODeviceType device_type,
    const TopologyDiscoveryOptions& topology_discovery_options) {
    ZoneScopedC(tracy::Color::DarkGreen);
    auto adjusted_topology_options = topology_discovery_options;
    if (adjusted_topology_options.device_init_failure_action != TopologyDiscoveryOptions::Action::THROW) {
        log_warning(LogUMD, "Ignoring device init. failures is not supported in Cluster. Overriding to THROW.");
        adjusted_topology_options.device_init_failure_action = TopologyDiscoveryOptions::Action::THROW;
    }
    adjusted_topology_options.io_device_type = device_type;
    adjusted_topology_options.soc_descriptor_path = sdesc_path;
    return TopologyDiscovery::discover(adjusted_topology_options).first;
}

}  // namespace tt::umd
