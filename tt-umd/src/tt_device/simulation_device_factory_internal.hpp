// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>

#include "tt-umd/simulation/simulation_server_protocol.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"

namespace tt::umd {

class SimulationClient;
class TTDevice;
class TTSimProtocol;

/**
 * A TTSim chip brought up in this process: chip_id's endpoint of the image at simulator_path, one of num_chips opened
 * over it. pci_bdf is the endpoint as TTSimCommunicator::enumerate_mmio_device_bdfs() reported it; unset, the
 * communicator finds it. The device comes back initialized (init_device()), with its SoC descriptor built from the
 * harvesting data the device reports, as on silicon.
 */
std::unique_ptr<TTDevice> create_tt_sim_tt_device(
    const std::filesystem::path &simulator_path,
    ChipId chip_id,
    int num_host_mem_channels = 0,
    size_t num_chips = 1,
    std::optional<uint32_t> pci_bdf = std::nullopt);

/**
 * A TTSim chip that a host in another process runs, reached through client. Built from the device identity the
 * connector already fetched over the socket: the connector needs the backend type to pick the device, so it owns the
 * single GET_DEVICE_INFO fetch.
 */
std::unique_ptr<TTDevice> create_tt_sim_client_tt_device(
    ChipId chip_id, std::unique_ptr<SimulationClient> client, const SimulationServerDeviceInfo &device_info);

/** Where a TTSim chip's simulator-only operations live; null when device is not a TTSim chip. */
TTSimProtocol *get_tt_sim_protocol(TTDevice &device);

}  // namespace tt::umd
