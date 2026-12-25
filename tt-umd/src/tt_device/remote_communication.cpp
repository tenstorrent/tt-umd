// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd/tt_device/remote_communication.hpp"

#include <memory>
#include <string>
#include <tt-logger/tt-logger.hpp>
#include <unordered_set>

#include "tt-umd/tt_device/remote_communication_legacy_firmware.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt-umd/utils/lock_manager.hpp"
#include "tt_device/remote_communication_internal.hpp"
#include "utils/lock_manager_internal.hpp"

#ifdef TT_UMD_BUILD_SIMULATION
#include "tt_device/protocol/tt_sim_protocol.hpp"
#include "tt_device/simulation_device_factory_internal.hpp"
#endif

namespace tt::umd {

bool is_simulated_in_this_process(TTDevice& gateway) {
#ifdef TT_UMD_BUILD_SIMULATION
    // A TTSim host runs the simulator in this process and names the chip after its pid. A TTSim client has no
    // simulator of its own: its chip lives in the host process, which other clients reach as well.
    const TTSimProtocol* tt_sim_protocol = get_tt_sim_protocol(gateway);
    return tt_sim_protocol != nullptr && tt_sim_protocol->get_communicator() != nullptr;
#else
    return false;
#endif
}

RemoteCommunication::RemoteCommunication(TTDevice* local_tt_device, const HostMemChannels* host_mem_channels) :
    local_tt_device_(local_tt_device), host_mem_channels_(host_mem_channels) {
    initialize_chip_mutex(
        MutexType::NON_MMIO,
        local_tt_device->get_communication_device_id(),
        local_tt_device->get_communication_device_type(),
        /*shared_across_processes=*/!is_simulated_in_this_process(*local_tt_device));
}

std::unique_ptr<RemoteCommunication> RemoteCommunication::create_remote_communication(
    TTDevice* local_tt_device, EthCoord target_chip, const HostMemChannels* host_mem_channels) {
    switch (local_tt_device->get_arch()) {
        case tt::ARCH::WORMHOLE_B0:
            return std::make_unique<RemoteCommunicationLegacyFirmware>(local_tt_device, target_chip, host_mem_channels);
        case tt::ARCH::BLACKHOLE:
            // Remote communication is not implemented on driver level for Blackhole.
            return nullptr;
        default:
            UMD_THROW(error::RuntimeError, "Remote communication is not supported for this architecture.");
    }
}

void RemoteCommunication::set_remote_transfer_ethernet_cores(
    const std::unordered_set<tt_xy_pair>& remote_transfer_eth_cores) {
    // Makes UMD aware of which ethernet cores have active links.
    // Based on this information, UMD determines which ethernet cores can be used for host->cluster non-MMIO transfers.
    // This overrides the default ethernet cores tagged for host to cluster routing in the constructor and must be
    // called for all MMIO devices, if default behaviour is not desired.
    remote_transfer_eth_cores_.assign(remote_transfer_eth_cores.begin(), remote_transfer_eth_cores.end());
    // The index pointed into the previous set. Keeping it can skip the first core of the new set, or run past the end
    // of a smaller set and make get_remote_transfer_ethernet_core() throw std::out_of_range.
    active_eth_core_idx = 0;
}

const std::vector<tt_xy_pair>& RemoteCommunication::get_remote_transfer_ethernet_cores() const {
    return remote_transfer_eth_cores_;
}

TTDevice* RemoteCommunication::get_local_device() { return local_tt_device_; }

void RemoteCommunication::set_host_mem_channels(const HostMemChannels* host_mem_channels) {
    host_mem_channels_ = host_mem_channels;
}

bool RemoteCommunication::has_host_mem_channels() const { return host_mem_channels_ != nullptr; }

tt_xy_pair RemoteCommunication::get_remote_transfer_ethernet_core() {
    if (remote_transfer_eth_cores_.size() > 8) {
        // We cannot use more than 8 cores for umd access in one direction. Thats because of the available buffering in
        // the outgoing eth channels.
        log_warning(
            LogUMD, "Number of active ethernet cores {} exceeds the maximum of 8.", remote_transfer_eth_cores_.size());
    }
    if (remote_transfer_eth_cores_.empty()) {
        UMD_THROW(error::RuntimeError, "No remote transfer ethernet cores set.");
    }
    return remote_transfer_eth_cores_.at(active_eth_core_idx);
}

void RemoteCommunication::update_active_eth_core_idx() {
    if (remote_transfer_eth_cores_.empty()) {
        UMD_THROW(
            error::RuntimeError, "Cannot update active Ethernet core index: no remote transfer Ethernet cores set.");
    }
    active_eth_core_idx = (active_eth_core_idx + 1) % remote_transfer_eth_cores_.size();
}

}  // namespace tt::umd
