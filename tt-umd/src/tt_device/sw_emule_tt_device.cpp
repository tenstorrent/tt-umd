// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd/tt_device/sw_emule_tt_device.hpp"

#include <memory>
#include <optional>
#include <utility>

#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/system_memory/simulation_sysmem_manager.hpp"
#include "tt_device/sw_emule_device_memory.hpp"
#include "tt_device_model/sw_emule_tt_device_model.hpp"

namespace tt::umd {

SWEmuleTTDevice::ModelHandle::ModelHandle(std::unique_ptr<SWEmuleTTDeviceModel> sw_emule_model) :
    sw_emule_model(sw_emule_model.get()), model(std::move(sw_emule_model)) {}

SWEmuleTTDevice::SWEmuleTTDevice(
    const SocDescriptor& soc_descriptor, std::optional<uint64_t> chip_uid, uint32_t num_host_mem_channels) :
    SWEmuleTTDevice(
        ModelHandle(std::make_unique<SWEmuleTTDeviceModel>(soc_descriptor, chip_uid, num_host_mem_channels)),
        soc_descriptor) {}

SWEmuleTTDevice::SWEmuleTTDevice(ModelHandle model, const SocDescriptor& soc_descriptor) :
    TTDevice(std::move(model.model)), sw_emule_model_(model.sw_emule_model) {
    set_soc_descriptor(soc_descriptor);
}

SWEmuleTTDevice::~SWEmuleTTDevice() = default;

SimulationSysmemManager* SWEmuleTTDevice::get_sysmem_manager() {
    return sw_emule_model_->get_system_memory_allocator();
}

const HostMemChannels* SWEmuleTTDevice::get_host_mem_channels() {
    return get_sysmem_manager()->get_host_mem_channels();
}

void* SWEmuleTTDevice::get_mapped_host_ptr(uint64_t noc_addr) {
    return get_sysmem_manager()->get_mapped_host_ptr(noc_addr);
}

void SWEmuleTTDevice::advance_device_execution() { SWEmuleDeviceMemory::advance_execution(); }

uint32_t SWEmuleTTDevice::l1_size() const { return sw_emule_model_->get_memory().l1_size(); }

uint64_t SWEmuleTTDevice::dram_bank_size() const { return sw_emule_model_->get_memory().dram_bank_size(); }

tt_emule::Core* SWEmuleTTDevice::get_core(tt_xy_pair translated_core_xy) {
    return sw_emule_model_->get_memory().get_core(translated_core_xy);
}

tt_emule::Core* SWEmuleTTDevice::get_dram_channel_backing(uint32_t channel) {
    return sw_emule_model_->get_memory().get_dram_channel_backing(channel);
}

std::optional<size_t> SWEmuleTTDevice::slot_of(tt_xy_pair translated_core_xy) const {
    return sw_emule_model_->get_memory().slot_of(translated_core_xy);
}

size_t SWEmuleTTDevice::num_pool_slots() const { return sw_emule_model_->get_memory().num_pool_slots(); }

uint64_t SWEmuleTTDevice::shm_harvest_mask() const { return sw_emule_model_->get_memory().shm_harvest_mask(); }

}  // namespace tt::umd
