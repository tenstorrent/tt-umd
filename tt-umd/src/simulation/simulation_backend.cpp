// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "simulation/simulation_backend.hpp"

#include <fmt/format.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <tt-logger/tt-logger.hpp>
#include <unordered_set>
#include <utility>
#include <vector>

#include "simulation/rtl_sim_ip_block_layout.hpp"
#include "simulation/rtl_sim_ip_layout_devices.hpp"
#include "simulation/simulation_client.hpp"
#include "simulation/simulation_device_identity.hpp"
#include "simulation/simulation_server_socket.hpp"
#include "system_memory/simulation_sysmem_manager.hpp"
#include "tt-umd/cluster_descriptor.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/simulation/simulation_server_protocol.hpp"
#include "tt-umd/simulation/simulator_info.hpp"
#include "tt-umd/simulation/simulator_paths.hpp"
#include "tt-umd/simulation/tt_sim_communicator.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/tt_device/remote_communication.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt_device/protocol/simulation_protocol.hpp"
#include "tt_device/protocol/tt_sim_protocol.hpp"
#include "tt_device/simulation_device_factory_internal.hpp"

namespace tt::umd {

namespace {

// Host path: bring up the in-process backend (the direct hot path). Serving, if requested, is
// started afterwards by the caller, once the host's topology is known -- it is part of what is served.
std::unique_ptr<TTDevice> make_host_device(
    SimulationBackendType backend, const std::filesystem::path& simulator_directory, int num_host_mem_channels) {
    if (backend == SimulationBackendType::TTSIM) {
        return create_tt_sim_tt_device(simulator_directory, /*chip_id=*/0, num_host_mem_channels);
    }
    return open_simulation_tt_device(simulator_directory, num_host_mem_channels);
}

// The topology the opened devices sit in. A simulator build, or a host serving one, may ship a
// cluster descriptor; when it does not, the chips that were actually opened are the whole topology,
// so a mock over exactly those says the same thing the rest of UMD says about a descriptor-less
// simulator.
std::shared_ptr<ClusterDescriptor> build_topology(
    const std::string& yaml,
    const std::map<ChipId, std::unique_ptr<TTDevice>>& devices,
    tt::ARCH arch,
    bool noc_translation_enabled) {
    if (!yaml.empty()) {
        return ClusterDescriptor::create_from_yaml_content(yaml);
    }
    std::unordered_set<ChipId> chip_ids;
    for (const auto& [chip_id, device] : devices) {
        chip_ids.insert(chip_id);
    }
    return ClusterDescriptor::create_mock_cluster(chip_ids, arch, noc_translation_enabled);
}

// Client path: build the device for the backend the host reports over the wire. A client runs no
// local backend, so the backend mostly just names the device; it still comes from the host so the
// right device is built (and so this stays correct if the backends diverge).
std::unique_ptr<TTDevice> make_client_device(
    ChipId chip_id, std::unique_ptr<SimulationClient> client, const SimulationServerDeviceInfo& info) {
    switch (info.backend_type) {
        case SimulationBackendType::TTSIM:
            return create_tt_sim_client_tt_device(chip_id, std::move(client), info);
        case SimulationBackendType::RTL:
            return create_rtl_sim_client_tt_device(chip_id, std::move(client), info);
    }
    // A value outside the enum means a corrupt/incompatible reply from the host; fail loudly rather
    // than silently defaulting to a backend class.
    UMD_THROW(
        error::RuntimeError,
        fmt::format("Host reported an unknown simulation backend kind ({})", static_cast<int>(info.backend_type)));
}

// What every socket of one Server answers alike. Shared by their request handlers, which outlive serve().
struct ServedTopology {
    std::string cluster_descriptor_yaml;
    std::function<void()> shutdown_handler;
};

// A device reached through another chip runs on no simulator itself, so it is backed by whatever backs that chip.
std::optional<SimulationBackendType> get_backend_type_of(TTDevice& device) {
    if (device.is_remote()) {
        return get_backend_type_of(*device.get_remote_communication()->get_local_device());
    }
    const std::optional<SimulationBackend::DeviceConnection> connection =
        simulation_backend().get_device_connection(device);
    return connection.has_value() ? std::optional<SimulationBackendType>(connection->backend) : std::nullopt;
}

// The identity a client builds its device from. A device reached through another chip runs on no simulator directly,
// so it is described without a simulator path, and with the backend of the device it is reached through.
SimulationServerDeviceInfo describe_served_device(TTDevice& device) {
    const std::optional<SimulationBackend::DeviceConnection> connection =
        simulation_backend().get_device_connection(device);
    return describe_device(
        device.get_soc_descriptor(),
        get_backend_type_of(device).value_or(SimulationBackendType::TTSIM),
        connection.has_value() ? connection->simulator : std::filesystem::path{});
}

// Serves one socket request against device: decodes the wire request, runs it and encodes the reply. Runs on the
// socket's connection threads, one per attached client; device_mutex keeps their accesses to device one at a time.
std::vector<uint8_t> handle_request(
    TTDevice& device,
    std::mutex& device_mutex,
    const ServedTopology& served,
    const std::vector<uint8_t>& request_bytes) {
    const SimulationServerRequest request = decode_request(request_bytes);

    // Device info and the cluster descriptor have reply messages of their own.
    if (request.command == SimulationServerCommand::GET_DEVICE_INFO) {
        try {
            return encode(describe_served_device(device));
        } catch (const std::exception& e) {
            log_warning(LogUMD, "Simulation server failed to serve device info: {}", e.what());
            SimulationServerDeviceInfo info;
            info.status = -1;
            return encode(info);
        }
    }
    if (request.command == SimulationServerCommand::GET_CLUSTER_DESCRIPTOR) {
        SimulationServerClusterDescriptor cluster_descriptor;
        cluster_descriptor.status = 0;
        cluster_descriptor.yaml = served.cluster_descriptor_yaml;
        return encode(cluster_descriptor);
    }
    // The handler only signals the owner; the owner tears the Server down from its own thread, which joins this one
    // after the acknowledgement is sent.
    if (request.command == SimulationServerCommand::SHUTDOWN) {
        if (served.shutdown_handler) {
            served.shutdown_handler();
        }
        return encode(SimulationServerResponse{});
    }

    // The client already translated the coordinate, so it must not be translated again.
    const CoreCoord core{request.x, request.y, CoreType::UNSPECIFIED, CoordSystem::LITERAL};

    SimulationServerResponse response;
    try {
        const std::lock_guard<std::mutex> lock(device_mutex);
        switch (request.command) {
            case SimulationServerCommand::READ:
                response.data.resize(request.size);
                device.read_data(response.data.data(), core, request.address, request.size);
                break;
            case SimulationServerCommand::WRITE:
                UMD_ASSERT(
                    request.data.size() >= request.size,
                    error::RuntimeError,
                    fmt::format(
                        "Write request payload ({} bytes) is smaller than its size field ({})",
                        request.data.size(),
                        request.size));
                device.write_data(request.data.data(), core, request.address, request.size);
                break;
            default:
                UMD_THROW(
                    error::RuntimeError,
                    fmt::format("Unknown simulation server command {}", static_cast<int>(request.command)));
        }
    } catch (const std::exception& e) {
        // A failed access is the client's to handle, as a silicon access error would be; the connection stays up.
        log_warning(LogUMD, "Simulation server failed to serve a client request: {}", e.what());
        response.status = -1;
        response.data.clear();
    }
    return encode(response);
}

class AvailableSimulationBackend final : public SimulationBackend {
public:
    // Stale sockets count too, so that a server directory whose host is gone is reported as such rather than taken for
    // a simulator.
    bool is_server_directory(const std::filesystem::path& simulator_path) const override {
        std::error_code ec;
        if (!std::filesystem::is_directory(simulator_path, ec)) {
            return false;
        }
        SimulationServerSocket::assert_directory_readable(simulator_path);
        return !SimulationServerSocket::sockets_in_directory(simulator_path).empty();
    }

    // A libttsim image without a SoC descriptor is told apart by the PCI device id it reports, the way KMD tells
    // silicon apart.
    tt::ARCH get_simulator_arch(const std::filesystem::path& simulator_path) const override {
        const std::string soc_descriptor_path = find_simulator_soc_descriptor_path(simulator_path);
        if (!soc_descriptor_path.empty()) {
            return SocArchDescriptor::get_arch_from_path(soc_descriptor_path);
        }
        UMD_ASSERT(
            simulator_path.extension() == ".so",
            error::RuntimeError,
            fmt::format(
                "{} not found: an RTL simulator declares its architecture only through its SoC descriptor.",
                get_simulator_soc_descriptor_path(simulator_path)));

        const uint16_t device_id = TTSimCommunicator::read_pci_device_id(simulator_path);
        const tt::ARCH arch = arch_from_pci_device_id(device_id);
        UMD_ASSERT(
            arch == tt::ARCH::WORMHOLE_B0 || arch == tt::ARCH::BLACKHOLE,
            error::RuntimeError,
            fmt::format(
                "Simulator {} reports PCI device id {:#x}, which has no built-in SoC descriptor. Place its "
                "soc_descriptor.yaml at {}.",
                simulator_path.string(),
                device_id,
                get_simulator_soc_descriptor_path(simulator_path)));
        log_debug(
            LogUMD,
            "Simulator {} reports PCI device id {:#x}: {}",
            simulator_path.string(),
            device_id,
            arch_to_str(arch));
        return arch;
    }

    // TTSim ships as a shared library; anything else is an RTL simulator build directory.
    SimulationBackendType get_backend_type(const std::filesystem::path& simulator_path) const override {
        return simulator_path.extension() == ".so" ? SimulationBackendType::TTSIM : SimulationBackendType::RTL;
    }

    std::vector<std::string> get_ip_layout_soc_descriptor_paths(
        const std::filesystem::path& simulator_path) const override {
        if (!std::filesystem::exists(simulator_path / RtlSimIpBlockLayout::FILE_NAME)) {
            return {};
        }
        const RtlSimIpBlockLayout layout(simulator_path);
        std::vector<std::string> soc_descriptor_paths;
        for (const auto& [device, access_points] : layout.get_devices()) {
            soc_descriptor_paths.push_back(layout.get_soc_descriptor(device).string());
        }
        return soc_descriptor_paths;
    }

    std::map<ChipId, std::unique_ptr<TTDevice>> create_ip_layout_tt_devices(
        const std::filesystem::path& simulator_path,
        const std::map<ChipId, size_t>& layout_devices,
        int num_host_mem_channels,
        bool launch_simulator) const override {
        const RtlSimIpBlockLayout layout(simulator_path);
        std::vector<IpDeviceId> devices_in_id_order;
        for (const auto& [device, access_points] : layout.get_devices()) {
            devices_in_id_order.push_back(device);
        }
        std::map<ChipId, IpDeviceId> ip_devices;
        for (const auto& [chip_id, position] : layout_devices) {
            ip_devices.emplace(chip_id, devices_in_id_order.at(position));
        }
        return create_rtl_sim_ip_layout_tt_devices(
            simulator_path, layout, ip_devices, num_host_mem_channels, launch_simulator);
    }

    std::map<ChipId, std::unique_ptr<TTDevice>> create_local_simulation_tt_devices(
        const std::filesystem::path& simulator_path,
        int num_host_mem_channels,
        const std::shared_ptr<SocArchDescriptor>& soc_arch_descriptor) const override {
        return open_local_simulation_tt_devices(simulator_path, num_host_mem_channels, soc_arch_descriptor);
    }

    std::unique_ptr<TTDevice> create_simulation_tt_device(
        const std::filesystem::path& simulator_path,
        const SocDescriptor& soc_descriptor,
        ChipId chip_id,
        size_t num_chips,
        int num_host_mem_channels) const override {
        return open_simulation_tt_device(simulator_path, soc_descriptor, chip_id, num_chips, num_host_mem_channels);
    }

    std::unique_ptr<TTDevice> create_simulation_tt_device(
        const std::filesystem::path& simulator_path, int num_host_mem_channels) const override {
        return open_simulation_tt_device(simulator_path, num_host_mem_channels);
    }

    // Only a TTSim device sizes its system memory as it is constructed; every other device leaves it to its chip.
    void grow_host_mem_channels(TTDevice& tt_device, int num_host_mem_channels) const override {
        if (TTSimProtocol* tt_sim_protocol = get_tt_sim_protocol(tt_device)) {
            tt_sim_protocol->grow_host_mem_channels(static_cast<uint32_t>(num_host_mem_channels));
        }
    }

    std::optional<uint32_t> get_pci_bdf(TTDevice& tt_device) const override {
        if (const TTSimProtocol* tt_sim_protocol = get_tt_sim_protocol(tt_device)) {
            return tt_sim_protocol->get_pci_bdf();
        }
        return std::nullopt;
    }

    const HostMemChannels* get_owned_host_mem_channels(TTDevice& tt_device) const override {
        if (const auto* sysmem_manager =
                dynamic_cast<const SimulationSysmemManager*>(tt_device.get_system_memory_allocator())) {
            return sysmem_manager->get_host_mem_channels();
        }
        return nullptr;
    }

    std::optional<DeviceConnection> get_device_connection(TTDevice& tt_device) const override {
        const auto* simulation_protocol = dynamic_cast<const SimulationProtocol*>(tt_device.get_device_protocol());
        if (simulation_protocol == nullptr) {
            return std::nullopt;
        }
        DeviceConnection connection;
        connection.role =
            simulation_protocol->client_mode() ? SimulationConnector::Role::Client : SimulationConnector::Role::Host;
        connection.simulator = simulation_protocol->simulator_path();
        connection.backend = simulation_protocol->backend_type();
        connection.socket = simulation_protocol->socket_path();
        return connection;
    }

    SimulationConnector::Result discover_as_host(const SimulationConnectorOptions& options) const override {
        SimulationConnector::Result result;
        std::map<ChipId, std::unique_ptr<TTDevice>>& devices = result.devices;
        const std::filesystem::path& simulator_path = options.simulator_directory;

        // Host: single chip for now. By default the host device stays private in-process (the direct hot path); serving
        // it is opt-in.
        constexpr ChipId chip_id = 0;
        const SimulationBackendType backend = get_backend_type(simulator_path);
        devices.emplace(chip_id, make_host_device(backend, simulator_path, options.num_host_mem_channels));

        result.connection.role = SimulationConnector::Role::Host;
        result.connection.simulator = simulator_path;
        result.connection.backend = backend;
        const SocDescriptor& soc_descriptor = devices.at(chip_id)->get_soc_descriptor();
        result.connection.arch = soc_descriptor.get_arch();
        // The host's topology is what the simulator build describes, never one a caller hands in: the
        // simulator was not configured from it, so it could name chips that have no device here.
        if (options.cluster_descriptor != nullptr) {
            log_warning(
                LogUMD,
                "Ignoring the cluster descriptor passed to the simulation host for {}; reporting the simulator's own "
                "topology instead.",
                simulator_path.string());
        }
        result.cluster_descriptor = build_topology(
            describe_cluster(simulator_path).yaml,
            devices,
            result.connection.arch,
            soc_descriptor.get_noc_translation_enabled());
        // Serve that same topology, so every client that attaches sees the cluster this host reports. The topology
        // needs the running simulator, so a server directory another live process has claimed fails only after the
        // launch.
        if (options.serve_over_sockets) {
            result.server = SimulationConnector::serve(
                {{chip_id, devices.at(chip_id).get()}}, *result.cluster_descriptor, options.server_directory);
            result.connection.server_directory = result.server->server_directory();
            result.connection.sockets = result.server->sockets();
        }
        return result;
    }

    SimulationConnector::Result discover_as_client(
        const std::filesystem::path& simulator_path,
        const std::map<ChipId, std::filesystem::path>& sockets) const override {
        SimulationConnector::Result result;
        std::map<ChipId, std::unique_ptr<TTDevice>>& devices = result.devices;

        // Taken from the first socket that answers, alongside the identity already fetched there:
        // one host serves the whole directory, so its topology describes every chip in it.
        std::string served_topology_yaml;
        bool noc_translation_enabled = false;
        // Multi-chip: one client device per per-chip socket in the directory (enumerated by
        // classify()). Chip ids come from the socket names, so they match the host's. A failure on
        // one socket (a dead or wedged host) only skips that chip -- it must not abort attaching to
        // the healthy ones.
        for (const auto& [chip_id, socket_file] : sockets) {
            try {
                auto client = std::make_unique<SimulationClient>(socket_file);
                // The connector owns the single GET_DEVICE_INFO fetch: it needs the backend type to
                // pick the device class, and passes the fetched identity into create_client so it is
                // not fetched again.
                const SimulationServerDeviceInfo info = fetch_device_info_from_host(*client);
                // A server directory is claimed atomically by one host (see
                // allocate_server_directory), so every socket in it is served by one process
                // running one simulator: the first socket that answers describes the whole
                // directory. Warn rather than silently describing only the first if that ever
                // fails to hold -- a hand-assembled directory mixing two servers' sockets is the
                // only way it can, and it should not pass unnoticed.
                if (result.devices.empty()) {
                    result.connection.simulator = info.simulator_path;
                    result.connection.backend = info.backend_type;
                    result.connection.arch = static_cast<tt::ARCH>(info.arch);
                    noc_translation_enabled = info.noc_translation_enabled;
                    // Fetched here, while this client is still ours to send on: it is moved into
                    // the device below.
                    served_topology_yaml = fetch_cluster_descriptor_yaml(*client);
                } else if (
                    info.simulator_path != result.connection.simulator.string() ||
                    info.backend_type != result.connection.backend ||
                    static_cast<tt::ARCH>(info.arch) != result.connection.arch) {
                    log_warning(
                        LogUMD,
                        "Simulation socket {} (chip {}) reports a different simulation than the rest of {}: "
                        "{} ({}/{}) instead of {} ({}/{}). Reporting the first; the directory is serving more "
                        "than one host.",
                        socket_file.string(),
                        chip_id,
                        simulator_path.string(),
                        info.simulator_path,
                        arch_to_str(static_cast<tt::ARCH>(info.arch)),
                        info.backend_type == SimulationBackendType::TTSIM ? "ttsim" : "rtl",
                        result.connection.simulator.string(),
                        arch_to_str(result.connection.arch),
                        result.connection.backend == SimulationBackendType::TTSIM ? "ttsim" : "rtl");
                }
                devices.emplace(chip_id, make_client_device(chip_id, std::move(client), info));
                // Only once the device is in: make_client_device() throws on a backend kind this
                // build doesn't know, and the catch below skips the chip. Recording the socket
                // first would leave connection.sockets naming a chip that has no device.
                result.connection.sockets.emplace(chip_id, socket_file);
            } catch (const std::exception& e) {
                log_warning(
                    LogUMD, "Skipping simulation socket {} (chip {}): {}", socket_file.string(), chip_id, e.what());
            }
        }
        // Every socket was present but none answered -- surface it rather than returning an empty,
        // successful-looking cluster.
        UMD_ASSERT(
            !devices.empty(),
            error::RuntimeError,
            fmt::format("No reachable simulation hosts among the sockets in {}", simulator_path.string()));
        result.connection.role = SimulationConnector::Role::Client;
        result.connection.server_directory = simulator_path;
        result.cluster_descriptor =
            build_topology(served_topology_yaml, devices, result.connection.arch, noc_translation_enabled);
        return result;
    }

    std::map<ChipId, std::function<std::vector<uint8_t>(const std::vector<uint8_t>&)>> make_server_request_handlers(
        const std::map<ChipId, TTDevice*>& devices,
        const ClusterDescriptor& cluster_descriptor,
        std::function<void()> shutdown_handler) const override {
        const auto served = std::make_shared<const ServedTopology>(
            ServedTopology{cluster_descriptor.serialize(), std::move(shutdown_handler)});
        std::map<ChipId, std::function<std::vector<uint8_t>(const std::vector<uint8_t>&)>> handlers;
        for (const auto& [chip_id, device] : devices) {
            handlers.emplace(
                chip_id,
                [device = device, served, device_mutex = std::make_shared<std::mutex>()](
                    const std::vector<uint8_t>& request_bytes) {
                    return handle_request(*device, *device_mutex, *served, request_bytes);
                });
        }
        return handlers;
    }
};

}  // namespace

const SimulationBackend& simulation_backend() {
    static const AvailableSimulationBackend backend;
    return backend;
}

}  // namespace tt::umd
