// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "simulation/simulation_backend.hpp"

#include <fmt/format.h>

#include <cstddef>
#include <cstdint>
#include <tt-logger/tt-logger.hpp>

#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/simulation/simulator_info.hpp"
#include "tt-umd/simulation/simulator_paths.hpp"
#include "tt-umd/simulation/tt_sim_communicator.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/tt_device/simulation_device_factory.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt_device/protocol/simulation_protocol.hpp"
#include "tt_device/protocol/tt_sim_protocol.hpp"
#include "tt_device/simulation_device_factory_internal.hpp"

namespace tt::umd {

namespace {

class AvailableSimulationBackend final : public SimulationBackend {
public:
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

    std::map<ChipId, std::unique_ptr<TTDevice>> create_local_simulation_tt_devices(
        const std::filesystem::path& simulator_path, int num_host_mem_channels) const override {
        return tt::umd::create_local_simulation_tt_devices(simulator_path, num_host_mem_channels);
    }

    std::unique_ptr<TTDevice> create_simulation_tt_device(
        const std::filesystem::path& simulator_path,
        const SocDescriptor& soc_descriptor,
        ChipId chip_id,
        size_t num_chips,
        int num_host_mem_channels) const override {
        return tt::umd::create_simulation_tt_device(
            simulator_path, soc_descriptor, chip_id, num_chips, num_host_mem_channels);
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

    // Every simulated device, local or attached to a simulation server as a client, talks through a
    // SimulationProtocol, which knows the simulator it reaches.
    std::optional<SimulationBackendType> get_backend_type(TTDevice& tt_device) const override {
        if (const auto* simulation_protocol =
                dynamic_cast<const SimulationProtocol*>(tt_device.get_device_protocol())) {
            return simulation_protocol->backend_type();
        }
        return std::nullopt;
    }
};

}  // namespace

const SimulationBackend& simulation_backend() {
    static const AvailableSimulationBackend backend;
    return backend;
}

}  // namespace tt::umd
