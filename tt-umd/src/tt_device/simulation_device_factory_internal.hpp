// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>

#include "tt-umd/simulation/simulation_server_protocol.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"

namespace tt::umd {

class RtlSimProtocol;
class RtlSimSession;
class SimulationClient;
class SocArchDescriptor;
class SocDescriptor;
class TTDevice;
class TTSimProtocol;
struct RtlSimDeviceAccess;

/**
 * The simulator-backed implementations of create_simulation_tt_device and create_local_simulation_tt_devices of
 * tt-umd/tt_device/simulation_device_factory.hpp, with their contracts.
 */
std::unique_ptr<TTDevice> open_simulation_tt_device(
    const std::filesystem::path &simulator_path, int num_host_mem_channels);

std::unique_ptr<TTDevice> open_simulation_tt_device(
    const std::filesystem::path &simulator_directory,
    const SocDescriptor &soc_descriptor,
    ChipId chip_id,
    size_t num_chips,
    int num_host_mem_channels);

std::map<ChipId, std::unique_ptr<TTDevice>> open_local_simulation_tt_devices(
    const std::filesystem::path &simulator_path,
    int num_host_mem_channels,
    const std::shared_ptr<SocArchDescriptor> &soc_arch_descriptor);

/**
 * A TTSim chip brought up in this process: chip_id's endpoint of the image at simulator_path, one of num_chips opened
 * over it. pci_bdf is the endpoint as TTSimCommunicator::enumerate_mmio_device_bdfs() reported it; unset, the
 * communicator finds it. The device comes back initialized (init_device()), with its SoC descriptor built from
 * soc_arch_descriptor (unset: the simulator's own, the soc_descriptor.yaml beside it, else the architecture's built-in
 * one) and the harvesting data the device reports, as on silicon.
 */
std::unique_ptr<TTDevice> create_tt_sim_tt_device(
    const std::filesystem::path &simulator_path,
    ChipId chip_id,
    int num_host_mem_channels = 0,
    size_t num_chips = 1,
    std::optional<uint32_t> pci_bdf = std::nullopt,
    std::shared_ptr<SocArchDescriptor> soc_arch_descriptor = nullptr);

/**
 * A TTSim chip that a host in another process runs, reached through client. Built from the device identity the
 * connector already fetched over the socket: the connector needs the backend type to pick the device, so it owns the
 * single GET_DEVICE_INFO fetch.
 */
std::unique_ptr<TTDevice> create_tt_sim_client_tt_device(
    ChipId chip_id, std::unique_ptr<SimulationClient> client, const SimulationServerDeviceInfo &device_info);

/** Where a TTSim chip's simulator-only operations live; null when device is not a TTSim chip. */
TTSimProtocol *get_tt_sim_protocol(TTDevice &device);

/** An RTL simulation chip in this process, over a session of its own on the build at simulator_directory. */
std::unique_ptr<TTDevice> create_rtl_sim_tt_device(
    const std::filesystem::path &simulator_directory,
    const SocDescriptor &soc_descriptor,
    ChipId chip_id,
    int num_host_mem_channels = 0);

/**
 * Device layout_device of the build's ip_layout.yaml, in session. The device talks over one of its access points, and
 * adds only that one's socket to the session, so the session starts once every device in it has been created. Devices
 * talking over the same socket share it.
 */
std::unique_ptr<TTDevice> create_rtl_sim_tt_device(
    const std::shared_ptr<RtlSimSession> &session,
    const RtlSimDeviceAccess &layout_device,
    const std::filesystem::path &simulator_directory,
    const SocDescriptor &soc_descriptor,
    ChipId chip_id,
    int num_host_mem_channels = 0);

/** An RTL simulation chip that a host in another process runs, reached through client. See the TTSim counterpart. */
std::unique_ptr<TTDevice> create_rtl_sim_client_tt_device(
    ChipId chip_id, std::unique_ptr<SimulationClient> client, const SimulationServerDeviceInfo &device_info);

/** Where an RTL simulation chip's simulator-only operations live; null when device is not an RTL simulation chip. */
RtlSimProtocol *get_rtl_sim_protocol(TTDevice &device);

}  // namespace tt::umd
