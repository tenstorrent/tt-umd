// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "simulation/simulation_backend.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

namespace {

constexpr const char* simulation_not_built_message =
    "Simulation requires a UMD build configured with -DTT_UMD_BUILD_SIMULATION=ON.";

class UnavailableSimulationBackend final : public SimulationBackend {
public:
    bool is_server_directory(const std::filesystem::path& /*simulator_path*/) const override {
        UMD_THROW(error::RuntimeError, simulation_not_built_message);
    }

    tt::ARCH get_simulator_arch(const std::filesystem::path& /*simulator_path*/) const override {
        UMD_THROW(error::RuntimeError, simulation_not_built_message);
    }

    SimulationBackendType get_backend_type(const std::filesystem::path& /*simulator_path*/) const override {
        UMD_THROW(error::RuntimeError, simulation_not_built_message);
    }

    std::vector<std::string> get_ip_layout_soc_descriptor_paths(
        const std::filesystem::path& /*simulator_path*/) const override {
        UMD_THROW(error::RuntimeError, simulation_not_built_message);
    }

    std::map<ChipId, std::unique_ptr<TTDevice>> create_ip_layout_tt_devices(
        const std::filesystem::path& /*simulator_path*/,
        const std::map<ChipId, size_t>& /*layout_devices*/,
        int /*num_host_mem_channels*/,
        bool /*launch_simulator*/) const override {
        UMD_THROW(error::RuntimeError, simulation_not_built_message);
    }

    std::map<ChipId, std::unique_ptr<TTDevice>> create_local_simulation_tt_devices(
        const std::filesystem::path& /*simulator_path*/,
        int /*num_host_mem_channels*/,
        const std::shared_ptr<SocArchDescriptor>& /*soc_arch_descriptor*/) const override {
        UMD_THROW(error::RuntimeError, simulation_not_built_message);
    }

    std::unique_ptr<TTDevice> create_simulation_tt_device(
        const std::filesystem::path& /*simulator_path*/,
        const SocDescriptor& /*soc_descriptor*/,
        ChipId /*chip_id*/,
        size_t /*num_chips*/,
        int /*num_host_mem_channels*/) const override {
        UMD_THROW(error::RuntimeError, simulation_not_built_message);
    }

    std::unique_ptr<TTDevice> create_simulation_tt_device(
        const std::filesystem::path& /*simulator_path*/, int /*num_host_mem_channels*/) const override {
        UMD_THROW(error::RuntimeError, simulation_not_built_message);
    }

    // No simulator exists in this build, so no device is simulated.
    std::optional<uint32_t> get_pci_bdf(TTDevice& /*tt_device*/) const override { return std::nullopt; }

    void grow_host_mem_channels(TTDevice& /*tt_device*/, int /*num_host_mem_channels*/) const override {}

    const HostMemChannels* get_owned_host_mem_channels(TTDevice& /*tt_device*/) const override { return nullptr; }

    std::optional<SimulationBackendType> get_backend_type(TTDevice& /*tt_device*/) const override {
        return std::nullopt;
    }

    std::optional<DeviceConnection> get_device_connection(TTDevice& /*tt_device*/) const override {
        return std::nullopt;
    }

    SimulationConnector::Result discover_as_host(const SimulationConnectorOptions& /*options*/) const override {
        UMD_THROW(error::RuntimeError, simulation_not_built_message);
    }

    SimulationConnector::Result discover_as_client(
        const std::filesystem::path& /*server_directory*/,
        const std::map<ChipId, std::filesystem::path>& /*sockets*/) const override {
        UMD_THROW(error::RuntimeError, simulation_not_built_message);
    }

    std::map<ChipId, std::function<std::vector<uint8_t>(const std::vector<uint8_t>&)>> make_server_request_handlers(
        const std::map<ChipId, TTDevice*>& /*devices*/,
        const ClusterDescriptor& /*cluster_descriptor*/,
        std::function<void()> /*shutdown_handler*/) const override {
        UMD_THROW(error::RuntimeError, simulation_not_built_message);
    }
};

}  // namespace

const SimulationBackend& simulation_backend() {
    static const UnavailableSimulationBackend backend;
    return backend;
}

}  // namespace tt::umd
