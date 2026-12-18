// SPDX-FileCopyrightText: © 2024 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

#include "tt-umd-utils/mutex_interface.hpp"
#include "tt-umd-workload/chip/chip.hpp"
#include "tt-umd/system_memory/host_mem_channels.hpp"
#include "tt-umd/system_memory/system_memory_allocator.hpp"
#include "tt-umd/system_memory/system_memory_buffer.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/communication_protocol.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/utils/lock_manager.hpp"

namespace tt::umd {
class SocDescriptor;
class SystemMemoryAllocator;

class LocalChip : public Chip {
public:
    /**
     * Create a LocalChip over a device this process reaches without going through another chip, on silicon and on a
     * simulator alike.
     *
     * The chip uses the host memory channels the device owns, when it owns them (an in-process simulated device);
     * otherwise it sets up its own through the device's system memory allocator, and a device without one has none.
     *
     * @param tt_device A non-remote TTDevice that has its SoC descriptor: initialized with init_device(), or one
     *                  TopologyDiscovery returned.
     * @param num_host_mem_channels Host memory channels to set up for the chip.
     */
    static std::unique_ptr<LocalChip> create(std::unique_ptr<TTDevice> tt_device, int num_host_mem_channels = 0);

    ~LocalChip() override;

    bool is_mmio_capable() const override;

    void start_device(uint32_t dram_membar_subchannel = 0) override;
    void close_device() override;

    TTDevice* get_tt_device() override;
    SystemMemoryAllocator* get_system_memory_allocator() override;
    const HostMemChannels* get_host_mem_channels() override;

    const SocDescriptor& get_soc_descriptor() const override { return tt_device_->get_soc_descriptor(); }

    void set_remote_transfer_ethernet_cores(const std::unordered_set<CoreCoord>& cores) override;
    void set_remote_transfer_ethernet_cores(const std::set<uint32_t>& channels) override;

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
    void dma_write_zero_copy(
        const SystemMemoryBuffer& buffer, size_t offset, size_t size, CoreCoord core, uint64_t addr) override;
    void dma_read_zero_copy(
        SystemMemoryBuffer& buffer, size_t offset, size_t size, CoreCoord core, uint64_t addr) override;

    int export_dmabuf(CoreCoord core, uint64_t addr, size_t size, IoOrdering ordering);

    void wait_for_non_mmio_flush() override;

    void l1_membar(const std::unordered_set<CoreCoord>& cores = {}) override;
    void dram_membar(const std::unordered_set<CoreCoord>& cores = {}) override;
    void dram_membar(const std::unordered_set<uint32_t>& channels, uint32_t subchannel = 0) override;

    void deassert_risc_resets() override;
    int get_clock() override;
    int get_numa_node() override;

private:
    LocalChip(std::unique_ptr<TTDevice> tt_device, uint32_t num_host_mem_channels, bool host_mem_in_single_buffer);

    // Allocates the channels' memory and binds channel N to NOC address noc_base + N * CHANNEL_STRIDE.
    void map_host_mem_channels();
    void unmap_host_mem_channels();

    // Owned by the device model; null when the device has no host memory access.
    SystemMemoryAllocator* system_memory_allocator_ = nullptr;

    // The channels the device owns, when it does; the chip then uses them in place of host_mem_channels_.
    const HostMemChannels* device_host_mem_channels_ = nullptr;

    HostMemChannels host_mem_channels_;

    // Whether the channels share one buffer, or each has its own.
    bool host_mem_in_single_buffer_ = false;

    // Memory behind host_mem_channels_ while the chip is started.
    std::vector<std::unique_ptr<SystemMemoryBuffer>> host_mem_channel_buffers_;

    // unique_lock is RAII, so if this member holds an object, the mutex is locked, if it is empty, the
    // mutex is unlocked.
    std::optional<std::unique_lock<MutexInterface>> chip_started_lock_;

    void initialize_default_chip_mutexes();
    void initialize_membars(uint32_t dram_subchannel);

    void set_membar_flag(
        const std::vector<CoreCoord>& cores, const uint32_t barrier_value, const uint64_t barrier_addr);
    void insert_host_to_device_barrier(const std::vector<CoreCoord>& cores, const uint64_t barrier_addr);

    std::unique_ptr<TTDevice> tt_device_ = nullptr;
};
}  // namespace tt::umd
