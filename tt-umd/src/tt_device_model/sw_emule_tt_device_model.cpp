// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device_model/sw_emule_tt_device_model.hpp"

#include <cassert>
#include <memory>

#include "io_window/sw_emule_io_window.hpp"
#include "system_memory/simulation_sysmem_manager.hpp"
#include "tt-umd/arch/architecture_implementation_factory.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/soc_descriptor.hpp"

namespace tt::umd {

SWEmuleTTDeviceModel::SWEmuleTTDeviceModel(
    const SocDescriptor& soc_descriptor, std::optional<uint64_t> chip_uid, uint32_t num_host_mem_channels) :
    memory_(soc_descriptor, chip_uid),
    protocol_(memory_),
    device_firmware_(soc_descriptor),
    architecture_impl_(create_architecture_implementation(soc_descriptor.get_arch())),
    soc_arch_descriptor_(std::make_shared<SocArchDescriptor>(soc_descriptor.get_arch())),
    sysmem_manager_(std::make_unique<SimulationSysmemManager>(num_host_mem_channels, soc_descriptor.get_arch())) {
    // An on-chip DRAM offset never exceeds its bank, so it can never reach the host-memory window, where an emulated
    // core's NOC address resolves to host memory instead.
    assert(memory_.dram_bank_size() < sysmem_manager_->get_noc_base() || sysmem_manager_->get_noc_base() == 0);
}

SWEmuleTTDeviceModel::~SWEmuleTTDeviceModel() = default;

std::unique_ptr<IoWindow> SWEmuleTTDeviceModel::create_io_window(
    TargetIoWindowConfig target, HostIoWindowConfig host, IoOrdering ordering) {
    return std::make_unique<SWEmuleIoWindow>(memory_, target, host, ordering);
}

void SWEmuleTTDeviceModel::advance_device_execution() { SWEmuleDeviceMemory::advance_execution(); }

}  // namespace tt::umd
