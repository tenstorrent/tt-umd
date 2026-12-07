// SPDX-FileCopyrightText: © 2024 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd-workload/chip/mock_chip.hpp"

#include <chrono>
#include <cstdint>
#include <type_traits>

#include "tt-umd/soc_descriptor.hpp"

namespace tt::umd {

static_assert(!std::is_abstract<MockChip>(), "MockChip must be non-abstract.");

MockChip::MockChip(const SocDescriptor& soc_descriptor) :
    Chip(soc_descriptor.get_arch()), soc_descriptor_(soc_descriptor) {}

bool MockChip::is_mmio_capable() const { return false; }

void MockChip::start_device(uint32_t dram_membar_subchannel) {}

void MockChip::close_device() {}

TTDevice* MockChip::get_tt_device() { return nullptr; }

SystemMemoryAllocator* MockChip::get_system_memory_allocator() { return nullptr; }

size_t MockChip::get_num_host_channels() { return 0; }

size_t MockChip::get_host_channel_size(std::uint32_t channel) { return 0; }

void MockChip::write_to_sysmem(uint16_t channel, const void* src, uint64_t sysmem_dest, uint32_t size) {}

void MockChip::read_from_sysmem(uint16_t channel, void* dest, uint64_t sysmem_src, uint32_t size) {}

void MockChip::write_to_device(CoreCoord core, const void* src, uint64_t l1_dest, size_t size, IoOrdering ordering) {}

void MockChip::read_from_device(CoreCoord core, void* dest, uint64_t l1_src, size_t size, IoOrdering ordering) {}

void MockChip::write_to_device_reg(CoreCoord core, const void* src, uint64_t reg_dest, uint32_t size) {}

void MockChip::read_from_device_reg(CoreCoord core, void* dest, uint64_t reg_src, uint32_t size) {}

void MockChip::dma_write_to_device(const void* src, size_t size, CoreCoord core, uint64_t addr) {}

void MockChip::dma_read_from_device(void* dst, size_t size, CoreCoord core, uint64_t addr) {}

void MockChip::dma_multicast_write(void* src, size_t size, CoreCoord core_start, CoreCoord core_end, uint64_t addr) {}

void MockChip::noc_multicast_write(
    const void* src, size_t size, CoreCoord core_start, CoreCoord core_end, uint64_t addr) {}

int MockChip::arc_msg(
    uint32_t msg_code,
    bool wait_for_done,
    const std::vector<uint32_t>& args,
    const std::chrono::milliseconds timeout_ms,
    uint32_t* return_3,
    uint32_t* return_4) {
    // This designates success for the ARC enable eth queue message.
    *return_3 = 1;
    return 0;
}

void MockChip::wait_for_non_mmio_flush() {}

void MockChip::l1_membar(const std::unordered_set<CoreCoord>& cores) {}

void MockChip::dram_membar(const std::unordered_set<CoreCoord>& cores) {}

void MockChip::dram_membar(const std::unordered_set<uint32_t>& channels, uint32_t subchannel) {}

void MockChip::deassert_risc_resets() {}

RiscType MockChip::get_risc_reset_state(CoreCoord core) { return RiscType::NONE; }

void MockChip::assert_risc_reset(CoreCoord core, const RiscType selected_riscs) {}

void MockChip::deassert_risc_reset(CoreCoord core, const RiscType selected_riscs, bool staggered_start) {}

void MockChip::set_cce_reset_vector(CoreCoord core, uint64_t reset_vector) {}

void MockChip::assert_risc_reset(const RiscType selected_riscs) {}

void MockChip::deassert_risc_reset(const RiscType selected_riscs, bool staggered_start) {}

int MockChip::get_clock() { return 0; }

int MockChip::get_numa_node() { return 0; }

void MockChip::set_remote_transfer_ethernet_cores(const std::unordered_set<CoreCoord>& cores) {}

void MockChip::set_remote_transfer_ethernet_cores(const std::set<uint32_t>& channels) {}
}  // namespace tt::umd
