// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "simulation/simulation_backend.hpp"

#include "simulation/simulator_paths.hpp"
#include "tt-umd/tt_device/simulation_device_factory.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt_device/protocol/tt_sim_protocol.hpp"
#include "tt_device/simulation_device_factory_internal.hpp"

namespace tt::umd {

namespace {

class AvailableSimulationBackend final : public SimulationBackend {
public:
    tt::ARCH get_simulator_arch(const std::filesystem::path& simulator_path) const override {
        return tt::umd::get_simulator_arch(simulator_path);
    }

    std::map<ChipId, std::unique_ptr<TTDevice>> create_local_simulation_tt_devices(
        const std::filesystem::path& simulator_path, int num_host_mem_channels) const override {
        return tt::umd::create_local_simulation_tt_devices(simulator_path, num_host_mem_channels);
    }

    std::optional<uint32_t> get_pci_bdf(TTDevice& tt_device) const override {
        if (const TTSimProtocol* tt_sim_protocol = get_tt_sim_protocol(tt_device)) {
            return tt_sim_protocol->get_pci_bdf();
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
