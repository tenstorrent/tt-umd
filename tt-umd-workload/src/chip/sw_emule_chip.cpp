// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd-workload/chip/sw_emule_chip.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <unordered_set>
#include <vector>

#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/system_memory/host_mem_channels.hpp"
#include "tt-umd/tt_device/sw_emule_tt_device.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

SWEmuleChip::SWEmuleChip(
    const SocDescriptor& soc_descriptor, std::optional<uint64_t> chip_uid, uint32_t num_host_mem_channels) :
    Chip(soc_descriptor.arch),
    tt_device_(std::make_unique<SWEmuleTTDevice>(soc_descriptor, chip_uid, num_host_mem_channels)) {}

SWEmuleChip::~SWEmuleChip() = default;

void SWEmuleChip::start_device(uint32_t) {}

void SWEmuleChip::close_device() {}

SWEmuleTTDevice* SWEmuleChip::get_tt_device() { return tt_device_.get(); }

SystemMemoryAllocator* SWEmuleChip::get_system_memory_allocator() { return tt_device_->get_system_memory_allocator(); }

const HostMemChannels* SWEmuleChip::get_host_mem_channels() { return tt_device_->get_host_mem_channels(); }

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
    tt_device_->write_to_device(src, core, l1_dest, size, get_selected_noc_id(), ordering);
}

void SWEmuleChip::read_from_device(CoreCoord core, void* dest, uint64_t l1_src, size_t size, IoOrdering ordering) {
    tt_device_->read_from_device(dest, core, l1_src, size, get_selected_noc_id(), ordering);
}

void SWEmuleChip::write_to_device_reg(CoreCoord core, const void* src, uint64_t reg_dest, uint32_t size) {
    tt_device_->write_to_device_reg(src, core, reg_dest, size, get_selected_noc_id());
}

void SWEmuleChip::read_from_device_reg(CoreCoord core, void* dest, uint64_t reg_src, uint32_t size) {
    tt_device_->read_from_device_reg(dest, core, reg_src, size, get_selected_noc_id());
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

}  // namespace tt::umd
