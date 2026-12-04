// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <unordered_set>
#include <vector>

#include "tt-umd-workload/chip/chip.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/tt_device/sw_emule_tt_device.hpp"

namespace tt::umd {

class HostMemChannels;

/// A chip tt-emule emulates in this process: a pass-through over its SWEmuleTTDevice, which owns the emulated memory.
/// Barriers, resets and power management are no-ops.
class SWEmuleChip : public Chip {
public:
    // See SWEmuleTTDevice for chip_uid.
    explicit SWEmuleChip(
        const SocDescriptor& soc_descriptor,
        std::optional<uint64_t> chip_uid = std::nullopt,
        uint32_t num_host_mem_channels = 0);
    ~SWEmuleChip() override;

    bool is_mmio_capable() const override { return false; }

    void start_device(uint32_t dram_membar_subchannel = 0) override;
    void close_device() override;

    SWEmuleTTDevice* get_tt_device() override;
    SystemMemoryAllocator* get_system_memory_allocator() override;

    const SocDescriptor& get_soc_descriptor() const override { return tt_device_->get_soc_descriptor(); }

    const HostMemChannels* get_host_mem_channels() override;
    std::size_t get_num_host_channels() override;
    std::size_t get_host_channel_size(std::uint32_t channel) override;
    void write_to_sysmem(uint16_t channel, const void* src, uint64_t sysmem_dest, uint32_t size) override;
    void read_from_sysmem(uint16_t channel, void* dest, uint64_t sysmem_src, uint32_t size) override;

    void write_to_device(
        CoreCoord core,
        const void* src,
        uint64_t l1_dest,
        size_t size,
        IoOrdering ordering = IoOrdering::STRICT) override;
    void read_from_device(
        CoreCoord core, void* dest, uint64_t l1_src, size_t size, IoOrdering ordering = IoOrdering::STRICT) override;
    void write_to_device_reg(CoreCoord core, const void* src, uint64_t reg_dest, uint32_t size) override;
    void read_from_device_reg(CoreCoord core, void* dest, uint64_t reg_src, uint32_t size) override;
    void dma_write_to_device(const void* src, size_t size, CoreCoord core, uint64_t addr) override;
    void dma_read_from_device(void* dst, size_t size, CoreCoord core, uint64_t addr) override;
    void dma_multicast_write(void* src, size_t size, CoreCoord core_start, CoreCoord core_end, uint64_t addr) override;
    void noc_multicast_write(
        const void* src, size_t size, CoreCoord core_start, CoreCoord core_end, uint64_t addr) override;

    void wait_for_non_mmio_flush() override;
    void l1_membar(const std::unordered_set<CoreCoord>& cores = {}) override;
    void dram_membar(const std::unordered_set<CoreCoord>& cores = {}) override;
    void dram_membar(const std::unordered_set<uint32_t>& channels, uint32_t subchannel = 0) override;
    void deassert_risc_resets() override;
    int arc_msg(
        uint32_t msg_code,
        bool wait_for_done = true,
        const std::vector<uint32_t>& args = {},
        const std::chrono::milliseconds timeout_ms = timeout::FIRMWARE_MESSAGE_TIMEOUT,
        uint32_t* return_3 = nullptr,
        uint32_t* return_4 = nullptr) override;
    int get_clock() override;
    int get_numa_node() override;
    void set_remote_transfer_ethernet_cores(const std::unordered_set<CoreCoord>& cores) override;
    void set_remote_transfer_ethernet_cores(const std::set<uint32_t>& channels) override;

    // The device's emulated memory, as the emulator reaches it. See SWEmuleTTDevice.
    uint32_t l1_size() const { return tt_device_->l1_size(); }

    uint64_t dram_bank_size() const { return tt_device_->dram_bank_size(); }

    tt_emule::Core* get_core(tt_xy_pair translated_core_xy) { return tt_device_->get_core(translated_core_xy); }

    tt_emule::Core* get_dram_channel_backing(uint32_t channel) { return tt_device_->get_dram_channel_backing(channel); }

    std::optional<size_t> slot_of(tt_xy_pair translated_core_xy) const {
        return tt_device_->slot_of(translated_core_xy);
    }

    size_t num_pool_slots() const { return tt_device_->num_pool_slots(); }

    uint64_t shm_harvest_mask() const { return tt_device_->shm_harvest_mask(); }

    void* get_mapped_host_ptr(uint64_t noc_addr) { return tt_device_->get_mapped_host_ptr(noc_addr); }

private:
    std::unique_ptr<SWEmuleTTDevice> tt_device_;
};

}  // namespace tt::umd
