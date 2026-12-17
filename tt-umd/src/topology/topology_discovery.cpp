// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd/topology/topology_discovery.hpp"

#include <fmt/format.h>

#include <chrono>
#include <cstdint>
#include <exception>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <tt-logger/tt-logger.hpp>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/utils.hpp"
#include "firmware/erisc_firmware.hpp"
#include "simulation/simulator_paths.hpp"
#include "topology/topology_discovery_base.hpp"
#include "topology/topology_discovery_blackhole.hpp"
#include "topology/topology_discovery_options_validation.hpp"
#include "topology/topology_discovery_quasar.hpp"
#include "topology/topology_discovery_wormhole.hpp"
#include "tt-umd-utils/internal/polling.hpp"
#include "tt-umd-utils/internal/tracy.hpp"
#include "tt-umd/arch/blackhole_implementation.hpp"
#include "tt-umd/cluster_description.hpp"
#include "tt-umd/cluster_descriptor.hpp"
#include "tt-umd/firmware/firmware_info_provider.hpp"
#include "tt-umd/firmware/firmware_utils.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/soc_arch_descriptor_factory.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/topology/topology_discovery_error.hpp"
#include "tt-umd/topology/topology_discovery_options.hpp"
#include "tt-umd/tt_device/protocol/pcie_interface.hpp"
#include "tt-umd/tt_device/remote_communication.hpp"
#include "tt-umd/tt_device/simulation_device_factory.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/tt_device/tt_device_error.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/communication_protocol.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/wormhole_eth.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt-umd/utils/semver.hpp"
#include "tt-umd/utils/timeouts.hpp"
#include "tt_device_model/grendel_table_selection.hpp"
#include "utils.hpp"

#ifdef TT_UMD_BUILD_SIMULATION
#include "tt-umd/tt_device/tt_sim_tt_device.hpp"
#endif

namespace tt::umd {

namespace {

// Converts a device initialization exception into a structured health error, if it is one of the
// recoverable hardware errors tracked in the cluster descriptor. Returns std::nullopt otherwise.
std::optional<ClusterDescriptor::DeviceHealthError> determine_device_init_error(error::UmdBaseException& err) {
    if (auto* fw_err = dynamic_cast<error::UmdException<error::FirmwareStartupError>*>(&err)) {
        return fw_err->error();
    }
    if (auto* noc_err = dynamic_cast<error::UmdException<error::NocHangError>*>(&err)) {
        return noc_err->error();
    }
    if (auto* bus_err = dynamic_cast<error::UmdException<error::BusHangError>*>(&err)) {
        return bus_err->error();
    }
    return std::nullopt;
}

// A simulated device has no PCIDevice behind it; the BDF it answers at is the endpoint its
// simulator image enumerated, which the device carries itself.
std::optional<uint32_t> simulated_pci_bdf(TTDevice* tt_device) {
#ifdef TT_UMD_BUILD_SIMULATION
    if (auto* sim_device = dynamic_cast<TTSimTTDevice*>(tt_device)) {
        return sim_device->get_pci_bdf();
    }
#endif
    return std::nullopt;
}

// Spelled the way PCIDevice spells a BDF, so descriptors from every source compare equal.
std::string format_pci_bdf(uint32_t domain, uint32_t bus, uint32_t device, uint32_t function) {
    return fmt::format("{:04x}:{:02x}:{:02x}.{:x}", domain, bus, device, function);
}

// Probe the architecture from the host bus. Returns ARCH::Invalid when no device on it can be read.
tt::ARCH probe_bus_architecture(IODeviceType io_device_type) {
    for (int device_number : enumerate_tt_devices(io_device_type)) {
        // A device whose arch cannot be read (e.g. one mid-reset) does not decide the bus; the next one does.
        try {
            return get_tt_device_arch(device_number, io_device_type);
        } catch (const std::exception& e) {
            log_debug(LogUMD, "Skipping device {} while probing the bus architecture: {}", device_number, e.what());
        }
    }
    return ARCH::Invalid;
}

}  // namespace

std::unique_ptr<TopologyDiscoveryBase> TopologyDiscoveryBase::create_topology_discovery(
    const TopologyDiscoveryOptions& options) {
    validate_discovery_options(options);

    // An endpoint has no bus to probe, so the descriptor names the architecture.
    if (options.endpoint.has_value()) {
        auto soc_arch_descriptor = std::make_shared<SocArchDescriptor>(options.soc_descriptor_path);
        if (soc_arch_descriptor->get_arch() != tt::ARCH::QUASAR) {
            UMD_THROW(
                error::RuntimeError,
                fmt::format(
                    "Endpoint topology discovery supports QUASAR only, but the SocArchDescriptor file on path {} "
                    "has architecture {}.",
                    options.soc_descriptor_path,
                    arch_to_str(soc_arch_descriptor->get_arch())));
        }
        log_info(LogUMD, "Creating TopologyDiscovery for architecture: {}", arch_to_str(tt::ARCH::QUASAR));
        return std::make_unique<TopologyDiscoveryQuasar>(std::move(soc_arch_descriptor), options);
    }

    // Without an endpoint or a simulator the devices are reached through the kernel driver, which
    // does not reach a chiplet package. The descriptor is read before the bus is probed so the refusal
    // does not depend on what is installed, and it is the device model's refusal, word for word.
    std::shared_ptr<SocArchDescriptor> soc_arch_descriptor = nullptr;
    if (!options.simulation.has_value() && !options.soc_descriptor_path.empty()) {
        soc_arch_descriptor = std::make_shared<SocArchDescriptor>(options.soc_descriptor_path);
        if (const std::optional<std::string> package = soc_arch_descriptor->get_package_name()) {
            UMD_THROW(error::RuntimeError, chiplet_package_over_kernel_driver_refusal(*package));
        }
    }

    // A simulator's architecture is read from the image itself rather than from the supplied
    // descriptor, which is what gives the cross-check below two things to compare -- a supplied
    // descriptor that disagrees with the image selects no topology at all instead of the subclass
    // of an architecture the devices are not.
    tt::ARCH current_arch = ARCH::Invalid;
    if (!options.simulation.has_value()) {
        current_arch = probe_bus_architecture(options.io_device_type);
    } else {
#ifdef TT_UMD_BUILD_SIMULATION
        current_arch = get_simulator_arch(options.simulation->simulator_path);
#else
        UMD_THROW(
            error::RuntimeError, "Simulation topology discovery requires a build with -DTT_UMD_BUILD_SIMULATION=ON.");
#endif
    }
    if (current_arch == ARCH::Invalid) {
        return nullptr;
    }

    if (options.soc_descriptor_path.empty()) {
        soc_arch_descriptor = create_soc_arch_descriptor(current_arch);
    } else {
        if (soc_arch_descriptor == nullptr) {
            soc_arch_descriptor = std::make_shared<SocArchDescriptor>(options.soc_descriptor_path);
        }
        if (soc_arch_descriptor->get_arch() != current_arch) {
            UMD_THROW(
                error::RuntimeError,
                fmt::format(
                    "Architecture {} in SocArchDescriptor file on path {} does not match the device architecture {}.",
                    arch_to_str(soc_arch_descriptor->get_arch()),
                    options.soc_descriptor_path,
                    arch_to_str(current_arch)));
        }
    }

    log_info(LogUMD, "Creating TopologyDiscovery for architecture: {}", arch_to_str(current_arch));
    switch (current_arch) {
        case tt::ARCH::WORMHOLE_B0:
            return std::make_unique<TopologyDiscoveryWormhole>(soc_arch_descriptor, options);
        case tt::ARCH::BLACKHOLE:
            return std::make_unique<TopologyDiscoveryBlackhole>(soc_arch_descriptor, options);
        default:
            UMD_THROW(error::RuntimeError, fmt::format("Unsupported architecture for topology discovery."));
    }
}

TopologyDiscoveryBase::TopologyDiscoveryBase(
    std::shared_ptr<SocArchDescriptor> soc_arch_descriptor, const TopologyDiscoveryOptions& options) :
    options(options), soc_arch_descriptor_(std::move(soc_arch_descriptor)) {}

std::unique_ptr<ClusterDescriptor> TopologyDiscoveryBase::create_ethernet_map() {
    ZoneScopedC(tracy::Color::DarkGreen);
    log_info(LogUMD, "Starting topology discovery.");
    get_connected_devices();
    retrain_eth_cores();
    discover_remote_devices();
    tunnel_remote_devices_over_all_gateway_links();
    log_info(LogUMD, "Completed topology discovery.");
    return fill_cluster_descriptor_info();
}

std::pair<std::unique_ptr<ClusterDescriptor>, std::map<ChipId, std::unique_ptr<TTDevice>>> TopologyDiscoveryBase::run(
    const TopologyDiscoveryOptions& options) {
    ZoneScopedC(tracy::Color::DarkGreen);

    TopologyDiscoveryOptions options_stateful_noc = options;
    options_stateful_noc.noc = get_selected_noc_id();

    std::map<ChipId, std::unique_ptr<TTDevice>> devices;
    std::unique_ptr<TopologyDiscoveryBase> td = TopologyDiscoveryBase::create_topology_discovery(options_stateful_noc);
    if (td == nullptr) {
        // No PCI/JTAG devices: still stamp cluster_id (and throw on an illegal supplied id).
        // Callers and the Python bindings go through discover() even on an empty machine.
        ClusterDescription description;
        description.cluster_id = utils::resolve_cluster_id(options.cluster_id);
        return std::make_pair(create_cluster_descriptor(std::move(description)), std::move(devices));
    }
    std::unique_ptr<ClusterDescriptor> cluster_desc = td->create_ethernet_map();
    // Resort devices by ChipID instead of internal unique identifiers.
    for (auto& [unique_id, device] : td->devices) {
        ChipId chip_id = td->asic_id_to_chip_id[unique_id];
        devices[chip_id] = std::move(device);
    }
    return std::make_pair(std::move(cluster_desc), std::move(devices));
}

std::pair<std::unique_ptr<ClusterDescriptor>, std::map<ChipId, std::unique_ptr<TTDevice>>> TopologyDiscovery::discover(
    const TopologyDiscoveryOptions& options) {
    return TopologyDiscoveryBase::run(options);
}

bool TopologyDiscoveryBase::init_device(TTDevice* tt_device, ChipId chip_id, const std::chrono::milliseconds timeout) {
    try {
        tt_device->init_device(timeout, options.noc);
    } catch (error::UmdBaseException& err) {
        if (options.device_init_failure_action == TopologyDiscoveryOptions::Action::THROW) {
            throw;
        }
        log_warning(LogUMD, err.message());
        if (std::optional<ClusterDescriptor::DeviceHealthError> health_error = determine_device_init_error(err)) {
            health_errors[generate_unhealthy_asic_id(chip_id)].push_back(std::move(*health_error));
        }
        return false;
    }
    return true;
}

void TopologyDiscoveryBase::add_local_device(std::unique_ptr<TTDevice> tt_device, int device_id) {
    ChipId chip_id = get_next_chip_id();

    // When coming out of reset, devices can take on the order of minutes to become ready.
    if (!init_device(tt_device.get(), chip_id, timeout::FIRMWARE_LONG_POST_RESET_TIMEOUT)) {
        uint64_t asic_id = generate_unhealthy_asic_id(chip_id);
        devices_to_discover.emplace(asic_id, std::move(tt_device));
        asic_id_to_chip_id.emplace(asic_id, chip_id);

        log_warning(
            LogUMD,
            "Discovered unhealthy {} device w/ MMIO, ID: {}, mocked ASIC ID: {}",
            DeviceTypeToString.at(options.io_device_type),
            device_id,
            asic_id);
        return;
    }

    // Check some things on first discovered MMIO device.
    if (devices_to_discover.empty()) {
        init_first_device(tt_device.get());
    }

    if (options.wait_on_ethernet_link_training) {
        wait_eth_cores_training(tt_device.get());
    }

    const SocDescriptor& soc_desc = tt_device->get_soc_descriptor();
    std::vector<CoreCoord> eth_cores = soc_desc.get_cores(CoreType::ETH);
    for (const CoreCoord& eth_core : eth_cores) {
        uint64_t board_id = get_local_board_id(tt_device.get(), eth_core);
        if (board_id != 0) {
            board_ids.insert(board_id);
            break;
        }
    }

    uint64_t asic_id = get_asic_id(tt_device.get());
    devices_to_discover.emplace(asic_id, std::move(tt_device));
    asic_id_to_chip_id.emplace(asic_id, chip_id);

    log_debug(
        LogUMD,
        "Discovered {} device w/ MMIO, ID: {}, ASIC ID: {}",
        DeviceTypeToString.at(options.io_device_type),
        device_id,
        asic_id);
}

void TopologyDiscoveryBase::get_connected_devices() {
    ZoneScopedC(tracy::Color::DarkGreen);

    // An endpoint is one package, and nothing enumerates it. No power state is requested: bring-up
    // owns the model behind an endpoint.
    if (options.endpoint.has_value()) {
        std::unique_ptr<TTDevice> tt_device = create_endpoint_device(options.io_device_type, *options.endpoint);
        UMD_ASSERT(
            tt_device != nullptr,
            error::RuntimeError,
            fmt::format("Endpoint topology discovery for {} created no device.", arch_to_str(get_topology_arch())));
        add_local_device(std::move(tt_device), 0);
        log_debug(LogUMD, "Discovered {} endpoint device(s).", devices_to_discover.size());
        return;
    }

    // Checked before the io_device_type switch below, and deliberately so: a simulator reports PCIe
    // as its transport, but create_tt_device(device_id, ...) would try to open /dev/tenstorrent for
    // it. A simulator image enumerates its own endpoints instead.
    if (options.simulation.has_value()) {
#ifdef TT_UMD_BUILD_SIMULATION
        // A simulator models PCIe and nothing else, so the devices created below are PCIe-modelled
        // whatever the caller asked for. Accepting JTAG here would label the cluster descriptor with
        // a transport none of its devices speak; refuse instead of misreporting it.
        UMD_ASSERT(
            options.io_device_type == IODeviceType::PCIe,
            error::RuntimeError,
            fmt::format(
                "Simulation topology discovery models PCIe, but {} was requested.",
                DeviceTypeToString.at(options.io_device_type)));
        for (auto& [chip_id, tt_device] : create_local_simulation_tt_devices(
                 options.simulation->simulator_path, options.simulation->num_host_mem_channels)) {
            add_local_device(std::move(tt_device), chip_id);
        }
        log_debug(LogUMD, "Discovered {} simulated device(s).", devices_to_discover.size());
        return;
#else
        UMD_THROW(
            error::RuntimeError, "Simulation topology discovery requires a build with -DTT_UMD_BUILD_SIMULATION=ON.");
#endif
    }

    for (int device_id : enumerate_tt_devices(options.io_device_type)) {
        std::unique_ptr<TTDevice> tt_device =
            create_tt_device(device_id, options.io_device_type, options.use_safe_api, soc_arch_descriptor_);
        if (!options.low_power) {
            tt_device->set_power_state(PowerState::HIGH, options.noc);
        }
        if (tt_device->get_arch() != get_topology_arch()) {
            log_warning(
                LogUMD,
                "Skipped device {} with different architecture: {}.",
                device_id,
                arch_to_str(tt_device->get_arch()));
            continue;
        }

        add_local_device(std::move(tt_device), device_id);
    }
    log_debug(LogUMD, "Discovered {} locally connected device(s).", devices_to_discover.size());
}

std::unique_ptr<TTDevice> TopologyDiscoveryBase::create_endpoint_device(
    [[maybe_unused]] IODeviceType transport, [[maybe_unused]] const EndpointDiscoveryOptions& endpoint) {
    UMD_THROW(
        error::RuntimeError,
        fmt::format("Endpoint topology discovery is not supported for {}.", arch_to_str(get_topology_arch())));
}

void TopologyDiscoveryBase::discover_remote_devices() {
    ZoneScopedC(tracy::Color::DarkGreen);
    std::set<uint64_t> discovered_devices = {};
    for (const auto& [current_device_asic_id, tt_device] : devices_to_discover) {
        discovered_devices.insert(current_device_asic_id);
        remote_asic_id_to_mmio_device_id.emplace(current_device_asic_id, current_device_asic_id);
        active_eth_channels_per_device.emplace(current_device_asic_id, std::set<uint32_t>());
    }
    if (!options.discover_remote_devices) {
        log_debug(LogUMD, "Discovering remote devices is disabled.");
    }
    while (!devices_to_discover.empty()) {
        auto it = devices_to_discover.begin();
        uint64_t current_device_asic_id = it->first;
        devices.emplace(current_device_asic_id, std::move(it->second));
        devices_to_discover.erase(it);

        // Skip discovery from unhealthy devices.
        if (is_marked_unhealthy(current_device_asic_id)) {
            continue;
        }

        TTDevice* tt_device = devices.at(current_device_asic_id).get();

        verify_fw_bundle_version(tt_device, current_device_asic_id);

        if (!options.discover_remote_devices) {
            continue;
        }
        log_debug(LogUMD, "Discovering from ASIC ID: {}", current_device_asic_id);

        const SocDescriptor& soc_desc = tt_device->get_soc_descriptor();
        std::vector<CoreCoord> eth_cores = soc_desc.get_cores(CoreType::ETH);
        for (const CoreCoord& eth_core : eth_cores) {
            const uint32_t channel = soc_desc.get_eth_channel_for_core(eth_core);

            if (is_eth_port_disabled(tt_device, eth_core)) {
                log_debug(
                    LogUMD,
                    "Skipping disabled ETH core {} on device ASIC ID: {} (port_disable_mask bit {} is set)",
                    eth_core.str(),
                    current_device_asic_id,
                    channel);
                continue;
            }

            const RiscType risc_reset_state = tt_device->get_risc_reset_state(eth_core);
            if ((risc_reset_state & RiscType::ERISC0) != RiscType::NONE) {
                log_debug(
                    LogUMD,
                    "Skipping disabled ETH core {} on device ASIC ID: {} (ERISC0 reset bit is high)",
                    eth_core.str(),
                    current_device_asic_id);
                continue;
            }

            // TODO: Temporary - heartbeat check disabled for Blackhole.
            if (tt_device->get_arch() != ARCH::BLACKHOLE &&
                !eth_heartbeat_running(tt_device, current_device_asic_id, eth_core)) {
                auto err = UMD_THROW_OR_RETURN(
                    options.eth_fw_heartbeat_failure == TopologyDiscoveryOptions::Action::THROW,
                    error::RuntimeError,
                    fmt::format(
                        "ETH core heartbeat check failed on device ASIC ID: {}, ETH core {}, post code: {:x}",
                        current_device_asic_id,
                        eth_core.str(),
                        get_eth_postcode(tt_device, eth_core)));
                log_warning(LogUMD, err.message());
                continue;
            }

            if (!verify_eth_core_fw_version(tt_device, current_device_asic_id, eth_core)) {
                log_warning(
                    LogUMD,
                    "Skipping discovery from device ASIC ID: {} ETH core {}",
                    current_device_asic_id,
                    eth_core.str());

                continue;
            }

            if (is_using_eth_coords() && eth_coords.find(current_device_asic_id) == eth_coords.end()) {
                auto local_eth_coord = get_local_eth_coord(tt_device, eth_core);
                if (local_eth_coord.has_value()) {
                    eth_coords.emplace(current_device_asic_id, local_eth_coord.value());
                    log_debug(
                        LogUMD,
                        "Device ASIC ID: {} has ETH coord: {}",
                        current_device_asic_id,
                        local_eth_coord.value());
                }
            }

            if (get_eth_training_status(tt_device, eth_core) != EthTrainingStatus::SUCCESS) {
                continue;
            }

            verify_routing_firmware_state(tt_device, current_device_asic_id, eth_core);

            log_debug(
                LogUMD,
                "Device ASIC ID: {} has active channel: {} ETH core: {}",
                current_device_asic_id,
                channel,
                eth_core.str());
            active_eth_channels_per_device.at(current_device_asic_id).insert(channel);
            uint64_t remote_asic_id = get_remote_asic_id(tt_device, eth_core);

            if (!is_board_id_included(get_remote_board_id(tt_device, eth_core)) ||
                (tt_device->get_arch() == ARCH::BLACKHOLE &&
                 discovered_devices.find(remote_asic_id) == discovered_devices.end())) {
                ethernet_connections_to_remote_devices.push_back(
                    {{current_device_asic_id, channel},
                     {remote_asic_id, get_logical_remote_eth_channel(tt_device, eth_core)}});
                log_debug(
                    LogUMD,
                    "Discovered remote device outside of host ASIC ID: {} over ETH core: {}",
                    remote_asic_id,
                    eth_core.str());

                continue;
            }

            if (discovered_devices.find(remote_asic_id) == discovered_devices.end()) {
                log_debug(
                    LogUMD, "Discovered remote device ASIC ID: {} over ETH core: {}", remote_asic_id, eth_core.str());
                uint64_t gateway_device_id = remote_asic_id_to_mmio_device_id.at(current_device_asic_id);
                std::optional<EthCoord> eth_coord = get_remote_eth_coord(tt_device, eth_core);
                std::unique_ptr<TTDevice> remote_device = create_remote_device(
                    eth_coord,
                    devices.at(gateway_device_id).get(),
                    active_eth_channels_per_device.at(gateway_device_id),
                    soc_arch_descriptor_);
                ChipId chip_id = get_next_chip_id();

                bool device_init_failed = !init_device(remote_device.get(), chip_id, timeout::FIRMWARE_STARTUP_TIMEOUT);
                if (device_init_failed) {
                    uint64_t mock_asic_id = generate_unhealthy_asic_id(chip_id);
                    devices_to_discover.emplace(mock_asic_id, std::move(remote_device));
                    asic_id_to_chip_id.emplace(mock_asic_id, chip_id);

                    log_warning(
                        LogUMD,
                        "Discovered remote device ASIC ID: {} is unhealthy. Assigned mock ASIC ID: {}",
                        remote_asic_id,
                        mock_asic_id);
                }
                if (!device_init_failed) {
                    if (options.wait_on_ethernet_link_training) {
                        wait_eth_cores_training(remote_device.get());
                    }
                    // Put device in discovery queue only if it is healthy.
                    devices_to_discover.emplace(remote_asic_id, std::move(remote_device));
                }

                // These actions are safe for both healthy and unhealthy devices.
                asic_id_to_chip_id.emplace(remote_asic_id, chip_id);
                active_eth_channels_per_device.emplace(remote_asic_id, std::set<uint32_t>());
                remote_asic_id_to_mmio_device_id.emplace(remote_asic_id, gateway_device_id);
                // This will prevent attempting init. of an unhealthy device over another ETH core.
                discovered_devices.insert(remote_asic_id);
            } else {
                log_debug(LogUMD, "Discovered link to ID: {} over ETH core: {}", remote_asic_id, eth_core.str());
                ethernet_connections.push_back(
                    {{current_device_asic_id, channel}, {remote_asic_id, get_remote_eth_channel(tt_device, eth_core)}});
            }
        }
    }

    patch_eth_connections();
}

void TopologyDiscoveryBase::tunnel_remote_devices_over_all_gateway_links() {
    std::unordered_map<TTDevice*, uint64_t> gateway_asic_ids;
    for (const auto& [asic_id, tt_device] : devices) {
        if (tt_device != nullptr && !tt_device->is_remote()) {
            gateway_asic_ids.emplace(tt_device.get(), asic_id);
        }
    }
    for (const auto& [asic_id, tt_device] : devices) {
        RemoteCommunication* remote_communication =
            tt_device != nullptr ? tt_device->get_remote_communication() : nullptr;
        if (remote_communication == nullptr) {
            continue;
        }
        TTDevice* gateway_device = remote_communication->get_local_device();
        remote_communication->set_remote_transfer_ethernet_cores(
            gateway_device->get_soc_descriptor().get_eth_xy_pairs_for_channels(
                active_eth_channels_per_device.at(gateway_asic_ids.at(gateway_device)), CoordSystem::TRANSLATED));
    }
}

std::unique_ptr<ClusterDescriptor> TopologyDiscoveryBase::fill_cluster_descriptor_info() {
    ClusterDescription description;

    // Workaround: a simulator reports PCIe with process-local ids, so skip the host query in simulation.
    const bool has_host_pci_devices = options.io_device_type == IODeviceType::PCIe && !options.simulation.has_value();

    // Asked of the open device rather than the host bus, so a platform with its own kernel driver reports its
    // devices too. A remote device is reached through a gateway and has no PCIe link of its own.
    auto local_pci_info = [has_host_pci_devices](TTDevice* tt_device) -> std::optional<PcieDeviceInfo> {
        if (!has_host_pci_devices || tt_device->is_remote() || tt_device->get_pcie_interface() == nullptr) {
            return std::nullopt;
        }
        return tt_device->get_pcie_interface()->get_device_info();
    };

    for (const auto& [current_device_asic_id, tt_device] : devices) {
        ChipId chip_id = asic_id_to_chip_id.at(current_device_asic_id);

        description.health_errors.insert({chip_id, std::move(health_errors[current_device_asic_id])});

        // Cluster descriptor is not designed to contain partial information about devices,
        // so we cannot add information about unhealthy devices.
        if (is_marked_unhealthy(current_device_asic_id)) {
            description.unhealthy_chips.push_back(chip_id);
            continue;
        }

        ChipDescription& chip = description.chips[chip_id];
        chip.arch = tt_device->get_arch();
        chip.unique_id = current_device_asic_id;
        ChipInfo chip_info = tt_device->get_chip_info(options.noc);
        chip.board_type = chip_info.board_type;
        chip.board_id = chip_info.board_id;
        chip.noc_translation_enabled = chip_info.noc_translation_enabled;
        chip.harvesting_masks = chip_info.harvesting_masks;
        chip.asic_location = chip_info.asic_location;

        if (!tt_device->is_remote()) {
            chip.mmio_device_id = tt_device->get_communication_device_id();
        }

        const std::optional<PcieDeviceInfo> pci_info = local_pci_info(tt_device.get());
        if (pci_info.has_value()) {
            chip.pci_bus_id = pci_info->bus;
        } else if (const std::optional<uint32_t> bdf = simulated_pci_bdf(tt_device.get())) {
            // Whatever bus the simulator placed the endpoint on, so tray and ASIC positions derive
            // from it as they do from a real bus id.
            chip.pci_bus_id = static_cast<uint16_t>((*bdf >> 8) & 0xFF);
        }

        // A simulated device reports PCIe but has no PCIDevice behind it, so its BDF is the one its
        // simulator image enumerated.
        if (options.io_device_type == IODeviceType::PCIe && !tt_device->is_remote()) {
            if (pci_info.has_value()) {
                chip.pci_bdf = format_pci_bdf(pci_info->domain, pci_info->bus, pci_info->device, pci_info->function);
                chip.pcie_lane_count = pci_info->lane_count;
            } else if (const std::optional<uint32_t> bdf = simulated_pci_bdf(tt_device.get())) {
                // A simulated link has no trained lane count.
                chip.pci_bdf = format_pci_bdf(0, (*bdf >> 8) & 0xFF, (*bdf >> 3) & 0x1F, *bdf & 0x7);
            }
        }

        if (eth_coords.empty()) {
            chip.closest_mmio_chip = asic_id_to_chip_id.at(remote_asic_id_to_mmio_device_id.at(current_device_asic_id));
        }

        if (is_using_eth_coords() && !eth_coords.empty()) {
            chip.eth_coord = eth_coords.at(current_device_asic_id);
        }
    }

    for (auto [ethernet_connection_logical, ethernet_connection_remote] : ethernet_connections) {
        description.eth_links.push_back(EthLink{
            asic_id_to_chip_id.at(ethernet_connection_logical.first),
            static_cast<EthernetChannel>(ethernet_connection_logical.second),
            asic_id_to_chip_id.at(ethernet_connection_remote.first),
            static_cast<EthernetChannel>(ethernet_connection_remote.second)});
    }

    for (auto [ethernet_connection_logical, ethernet_connection_remote] : ethernet_connections_to_remote_devices) {
        description.remote_eth_links.push_back(RemoteEthLink{
            asic_id_to_chip_id.at(ethernet_connection_logical.first),
            static_cast<EthernetChannel>(ethernet_connection_logical.second),
            ethernet_connection_remote.first,
            static_cast<EthernetChannel>(ethernet_connection_remote.second)});
    }

    for (const auto& [current_chip_asic_id, active_eth_channels] : active_eth_channels_per_device) {
        if (is_marked_unhealthy(current_chip_asic_id)) {
            continue;
        }
        const uint32_t num_eth_channels = static_cast<uint32_t>(
            devices.at(current_chip_asic_id)->get_soc_descriptor().get_cores(CoreType::ETH).size());
        ChipDescription& chip = description.chips.at(asic_id_to_chip_id.at(current_chip_asic_id));
        for (int i = 0; i < num_eth_channels; i++) {
            chip.idle_eth_channels.insert(i);
        }

        for (const auto& active_channel : active_eth_channels) {
            chip.active_eth_channels.insert(active_channel);
            chip.idle_eth_channels.erase(active_channel);
        }
    }
    // The caller-supplied cluster id, else the OS hostname. Stays unset if neither is usable.
    description.cluster_id = utils::resolve_cluster_id(options.cluster_id);
    description.io_device_type = options.io_device_type;
    description.eth_fw_version = expected_eth_fw_version;
    description.fw_bundle_version = first_fw_bundle_version;

    // A simulator's harvesting is whatever its image chose to model and need not match its board
    // type -- TTSim's single-chip Wormhole image reports an n150 with nothing harvested. The masks
    // still come from the device; only the board-level expectation is dropped.
    const bool check_harvesting_counts = !options.simulation.has_value();
    return create_cluster_descriptor(std::move(description), options.discover_remote_devices, check_harvesting_counts);
}

TTDevice* TopologyDiscoveryBase::get_tt_device(const uint64_t asic_id) {
    if (devices_to_discover.find(asic_id) != devices_to_discover.end()) {
        return devices_to_discover.at(asic_id).get();
    }
    return devices.at(asic_id).get();
}

uint64_t TopologyDiscoveryBase::get_asic_id(TTDevice* tt_device) {
    // This function should return a unique ID for the device. At the moment we are going to use mangled board ID
    // and asic location from active (connected) ETH cores. If we have multiple ETH cores, we will use the first
    // one. If we have no ETH cores, we will use the board ID, since no other device can have the same board ID.
    // Using board ID should happen only for unconnected boards (N150, P150).
    const SocDescriptor& soc_desc = tt_device->get_soc_descriptor();
    std::vector<CoreCoord> eth_cores = soc_desc.get_cores(CoreType::ETH);

    for (const CoreCoord& eth_core : eth_cores) {
        if (get_eth_training_status(tt_device, eth_core) != EthTrainingStatus::SUCCESS) {
            continue;
        }

        return get_local_asic_id(tt_device, eth_core);
    }

    return get_unconnected_device_id(tt_device);
}

void TopologyDiscoveryBase::patch_eth_connections() {}

void TopologyDiscoveryBase::verify_fw_bundle_version(TTDevice* tt_device, uint64_t asic_id) {
    FirmwareBundleVersion fw_bundle_version =
        tt_device->get_firmware_info_provider()->get_firmware_version(options.noc);

    if (first_fw_bundle_version.has_value()) {
        if (fw_bundle_version != first_fw_bundle_version.value()) {
            auto err = UMD_THROW_OR_RETURN(
                options.cmfw_mismatch_action == TopologyDiscoveryOptions::Action::THROW,
                error::CMFWMismatchError,
                *tt_device,
                asic_id,
                first_fw_bundle_version.value(),
                fw_bundle_version);
            log_warning(LogUMD, err.message());
            health_errors[asic_id].push_back(std::move(err));
        }
        return;
    }

    const tt::ARCH arch = tt_device->get_arch();
    first_fw_bundle_version = fw_bundle_version;
    log_info(LogUMD, "Established firmware bundle version: {}", fw_bundle_version.to_string());
    FirmwareBundleVersion minimum_compatible_fw_bundle_version = get_minimum_compatible_firmware_version(arch);
    FirmwareBundleVersion latest_supported_fw_bundle_version = get_latest_supported_firmware_version(arch);
    log_debug(
        LogUMD,
        "System firmware bundle version: {}. UMD supported firmware bundle versions: {} - {}.{}",
        fw_bundle_version.to_string(),
        minimum_compatible_fw_bundle_version.to_string(),
        latest_supported_fw_bundle_version.to_string(),
        fw_bundle_version > latest_supported_fw_bundle_version
            ? fmt::format(
                  " Firmware bundle version is newer than the latest fully tested version for {} architecture. Newest "
                  "features may not be supported.",
                  arch_to_str(arch))
            : "");

    if (fw_bundle_version < minimum_compatible_fw_bundle_version) {
        auto err = UMD_THROW_OR_RETURN(
            options.cmfw_unsupported_action == TopologyDiscoveryOptions::Action::THROW,
            error::UnsupportedCMFWError,
            *tt_device,
            asic_id,
            fw_bundle_version,
            minimum_compatible_fw_bundle_version);
        log_warning(LogUMD, err.message());
        health_errors[asic_id].push_back(std::move(err));
        return;
    }
}

void TopologyDiscoveryBase::wait_eth_cores_training(TTDevice* tt_device, const std::chrono::milliseconds timeout_ms) {
    ZoneScopedC(tracy::Color::DarkGreen);
    log_debug(LogUMD, "Waiting on ethernet link training on device: {}", tt_device->get_communication_device_id());
    auto timeout_left = timeout_ms;
    const SocDescriptor& soc_desc = tt_device->get_soc_descriptor();
    const std::vector<CoreCoord> eth_cores = soc_desc.get_cores(CoreType::ETH);
    for (const CoreCoord& eth_core : eth_cores) {
        const auto start = std::chrono::steady_clock::now();
        tt_device->wait_eth_core_training(eth_core, timeout_left, options.noc);
        timeout_left -= std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    }
    log_debug(
        LogUMD,
        "Completed ethernet link training on device: {} after {} ms.",
        tt_device->get_communication_device_id(),
        (timeout_ms - timeout_left).count());
}

bool TopologyDiscoveryBase::is_board_id_included(uint64_t board_id) const {
    return board_ids.find(board_id) != board_ids.end();
}

bool TopologyDiscoveryBase::verify_eth_core_fw_version(TTDevice* tt_device, uint64_t asic_id, CoreCoord eth_core) {
    SemVer eth_fw_version = get_eth_fw_version_from_core(tt_device, eth_core);

    bool eth_fw_problem = false;
    if (!expected_eth_fw_version.has_value()) {
        expected_eth_fw_version = tt_device->get_firmware_info_provider()->get_eth_fw_version_semver(options.noc);
        if (expected_eth_fw_version.has_value()) {
            log_debug(LogUMD, "Expected ETH FW version from telemetry: {}", expected_eth_fw_version->to_string());
        } else {
            expected_eth_fw_version = eth_fw_version;
            log_debug(
                LogUMD, "Established ETH FW version from first discovered ETH core: {}", eth_fw_version.to_string());
        }

        SemVer minimum_supported = (get_topology_arch() == ARCH::BLACKHOLE)
                                       ? erisc_firmware::BH_MIN_ERISC_FW_SUPPORTED_VERSION
                                       : erisc_firmware::WH_MIN_ERISC_FW_SUPPORTED_VERSION;
        if (*expected_eth_fw_version < minimum_supported) {
            log_warning(
                LogUMD,
                "The expected ETH firmware version {} is older than the minimum supported version {}",
                expected_eth_fw_version->str(),
                minimum_supported.str());
            eth_fw_problem = true;
        }
    }

    if (eth_fw_version != *expected_eth_fw_version) {
        auto err = error::EthFirmwareMismatchError(
            *tt_device, asic_id, expected_eth_fw_version.value(), eth_fw_version, eth_core);
        log_warning(LogUMD, err.message());
        health_errors[asic_id].push_back(std::move(err));
        eth_fw_problem = true;
    }

    return (options.eth_fw_mismatch_action == TopologyDiscoveryOptions::Action::IGNORE) || !eth_fw_problem;
}

bool TopologyDiscoveryBase::eth_heartbeat_running(TTDevice* tt_device, uint64_t asic_id, CoreCoord eth_core) {
    const auto start = std::chrono::steady_clock::now();
    uint32_t previous_reading = 0;
    // First loop: Wait until heartbeat changes from 0 (post reset).
    while (true) {
        uint32_t current_reading = get_eth_heartbeat(tt_device, eth_core);

        if (current_reading != 0) {
            previous_reading = current_reading;
            break;
        }

        if (utils::check_timeout(start, timeout::ETH_STARTUP_TIMEOUT)) {
            auto err = UMD_THROW_OR_RETURN(
                options.eth_fw_heartbeat_failure == TopologyDiscoveryOptions::Action::THROW,
                error::EthFirmwareHeartbeatError,
                *tt_device,
                asic_id,
                current_reading,
                eth_core);
            log_warning(LogUMD, err.message());
            health_errors[asic_id].push_back(std::move(err));
            return false;
        }

        std::this_thread::sleep_for(std::chrono::microseconds(10));
    }

    // Second loop: Wait for heartbeat to change.
    const auto second_start = std::chrono::steady_clock::now();
    while (true) {
        uint32_t current_reading = get_eth_heartbeat(tt_device, eth_core);
        uint32_t signature = (current_reading >> 16);

        if (signature != erisc_firmware::BASE_FW_HEARTBEAT_SIGNATURE &&
            signature != erisc_firmware::METAL_FW_HEARTBEAT_SIGNATURE &&
            signature != erisc_firmware::FABRIC_HEARTBEAT_SIGNATURE) {
            log_warning(
                LogUMD,
                "Read invalid heartbeat signature: {:#x} from ETH core: {}, FW possibly corrupted.",
                current_reading,
                eth_core.str());
            return false;
        }

        if (previous_reading != current_reading) {
            return true;
        }

        if (utils::check_timeout(second_start, timeout::ETH_HEARTBEAT_TIMEOUT)) {
            auto err = UMD_THROW_OR_RETURN(
                options.eth_fw_heartbeat_failure == TopologyDiscoveryOptions::Action::THROW,
                error::EthFirmwareHeartbeatError,
                *tt_device,
                asic_id,
                current_reading,
                eth_core);
            log_warning(LogUMD, err.message());
            health_errors[asic_id].push_back(std::move(err));
            return false;
        }

        std::this_thread::sleep_for(std::chrono::microseconds(10));
    }
}

EthTrainingStatus TopologyDiscoveryBase::get_eth_training_status(TTDevice* tt_device, const CoreCoord eth_core) {
    return tt_device->get_device_firmware()->get_eth_core_training_status(
        tt_device->get_soc_descriptor().translate_chip_coord_to_translated(eth_core, options.noc), options.noc);
}

}  // namespace tt::umd
