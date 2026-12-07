// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd-workload/chip/sw_emule_chip.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/system_memory/host_mem_channels.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt_device/sw_emule_device_memory.hpp"
#include "tt_device/sw_emule_tt_device.hpp"
#include "tt_device_model/sw_emule_tt_device_model.hpp"

namespace tt::umd {

std::unordered_map<tt_xy_pair, size_t> build_worker_slot_map(const SocDescriptor& soc_descriptor) {
    return SWEmuleDeviceMemory::worker_slot_map(soc_descriptor);
}

SWEmuleChip::SWEmuleChip(
    const SocDescriptor& soc_descriptor, std::optional<uint64_t> chip_uid, uint32_t num_host_mem_channels) :
    Chip(soc_descriptor.arch) {
    auto model = std::make_unique<SWEmuleTTDeviceModel>(soc_descriptor, chip_uid, num_host_mem_channels);
    emule_model_ = model.get();
    tt_device_ = std::make_unique<SWEmuleTTDevice>(std::move(model), soc_descriptor);
}

SWEmuleChip::~SWEmuleChip() = default;

void SWEmuleChip::start_device(uint32_t) {}

void SWEmuleChip::close_device() {}

TTDevice* SWEmuleChip::get_tt_device() { return tt_device_.get(); }

SystemMemoryAllocator* SWEmuleChip::get_system_memory_allocator() {
    return emule_model_->get_system_memory_allocator();
}

const HostMemChannels* SWEmuleChip::get_host_mem_channels() {
    return emule_model_->get_system_memory_allocator()->get_host_mem_channels();
}

size_t SWEmuleChip::get_num_host_channels() { return get_host_mem_channels()->get_num_channels(); }

size_t SWEmuleChip::get_host_channel_size(std::uint32_t channel) {
    UMD_ASSERT(
        channel < get_num_host_channels(),
        error::RuntimeError,
        "Querying size for a host channel that does not exist.");
    return get_host_mem_channels()->get_channel_size(channel);
}

void SWEmuleChip::write_to_sysmem(uint16_t channel, const void* src, uint64_t sysmem_dest, uint32_t size) {
    get_host_mem_channels()->write_to_channel(channel, src, sysmem_dest, size);
}

void SWEmuleChip::read_from_sysmem(uint16_t channel, void* dest, uint64_t sysmem_src, uint32_t size) {
    get_host_mem_channels()->read_from_channel(channel, dest, sysmem_src, size);
}

void SWEmuleChip::write_to_device(CoreCoord core, const void* src, uint64_t l1_dest, size_t size, IoOrdering ordering) {
    tt_device_->write_data(src, core, l1_dest, size, get_selected_noc_id(), ordering);
}

void SWEmuleChip::read_from_device(CoreCoord core, void* dest, uint64_t l1_src, size_t size, IoOrdering ordering) {
    tt_device_->read_data(dest, core, l1_src, size, get_selected_noc_id(), ordering);
}

void SWEmuleChip::write_to_device_reg(CoreCoord core, const void* src, uint64_t reg_dest, uint32_t size) {
    tt_device_->write_ctrl(src, core, reg_dest, size, get_selected_noc_id());
}

void SWEmuleChip::read_from_device_reg(CoreCoord core, void* dest, uint64_t reg_src, uint32_t size) {
    tt_device_->read_ctrl(dest, core, reg_src, size, get_selected_noc_id());
}

void SWEmuleChip::dma_write_to_device(const void* src, size_t size, CoreCoord core, uint64_t addr) {
    write_to_device(core, src, addr, size);
}

void SWEmuleChip::dma_read_from_device(void* dst, size_t size, CoreCoord core, uint64_t addr) {
    read_from_device(core, dst, addr, size);
}

void SWEmuleChip::dma_multicast_write(void*, size_t, CoreCoord, CoreCoord, uint64_t) {
    UMD_THROW(error::RuntimeError, "SWEmuleChip::dma_multicast_write is not implemented");
}

void SWEmuleChip::noc_multicast_write(const void*, size_t, CoreCoord, CoreCoord, uint64_t) {
    UMD_THROW(error::RuntimeError, "SWEmuleChip::noc_multicast_write is not implemented");
}

void SWEmuleChip::wait_for_non_mmio_flush() {}

void SWEmuleChip::l1_membar(const std::unordered_set<CoreCoord>&) {}

void SWEmuleChip::dram_membar(const std::unordered_set<CoreCoord>&) {}

void SWEmuleChip::dram_membar(const std::unordered_set<uint32_t>&, uint32_t) {}

void SWEmuleChip::deassert_risc_resets() {}

void SWEmuleChip::set_cce_reset_vector(CoreCoord, uint64_t) {}

int SWEmuleChip::arc_msg(
    uint32_t, bool, const std::vector<uint32_t>&, const std::chrono::milliseconds, uint32_t* return_3, uint32_t*) {
    if (return_3) {
        *return_3 = 1;
    }
    return 0;
}

int SWEmuleChip::get_clock() { return 0; }

int SWEmuleChip::get_numa_node() { return 0; }

void SWEmuleChip::set_remote_transfer_ethernet_cores(const std::unordered_set<CoreCoord>&) {}

void SWEmuleChip::set_remote_transfer_ethernet_cores(const std::set<uint32_t>&) {}

uint32_t SWEmuleChip::l1_size() const { return emule_model_->get_memory().l1_size(); }

uint64_t SWEmuleChip::dram_bank_size() const { return emule_model_->get_memory().dram_bank_size(); }

tt_emule::Core* SWEmuleChip::get_core(tt_xy_pair translated_core_xy) {
    return emule_model_->get_memory().get_core(translated_core_xy);
}

tt_emule::Core* SWEmuleChip::get_dram_channel_backing(uint32_t channel) {
    return emule_model_->get_memory().get_dram_channel_backing(channel);
}

std::optional<size_t> SWEmuleChip::slot_of(tt_xy_pair translated_core_xy) const {
    return emule_model_->get_memory().slot_of(translated_core_xy);
}

size_t SWEmuleChip::num_pool_slots() const { return emule_model_->get_memory().num_pool_slots(); }

uint64_t SWEmuleChip::shm_harvest_mask() const { return emule_model_->get_memory().shm_harvest_mask(); }

void* SWEmuleChip::get_mapped_host_ptr(uint64_t noc_addr) {
    return emule_model_->get_system_memory_allocator()->get_mapped_host_ptr(noc_addr);
}

}  // namespace tt::umd
