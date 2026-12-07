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
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "tt-umd-workload/chip/chip.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/xy_pair.hpp"

namespace tt_emule {
class Core;
}  // namespace tt_emule

namespace tt::umd {

class HostMemChannels;
class SWEmuleTTDeviceModel;

// TRANSLATED Tensix core -> worker-pool slot, in the SoC descriptor's deterministic order.
//
// A free function: a rank resolving a fabric write into a chip another process owns has that chip's SocDescriptor
// but no device for it, and must derive the same layout to index the peer's shared segment.
std::unordered_map<tt_xy_pair, size_t> build_worker_slot_map(const SocDescriptor& soc_descriptor);

/// A chip tt-emule emulates in this process: a pass-through over its TTDevice. The device's model owns the emulated
/// memory: one tt_emule::Core per core, worker L1 carved out of one pool at slots the SoC descriptor fixes, so a slot
/// index is an identity another process can resolve when the pool is shared (TT_EMULE_CHIP_SHM). Barriers, resets
/// and power management are no-ops.
class SWEmuleChip : public Chip {
public:
    // chip_uid is the chip's globally stable unique id, which names the shared L1 segment under TT_EMULE_CHIP_SHM. It
    // must not be the ChipId, which each process renumbers from 0 for its visible chips, and it is std::nullopt when
    // the chip has no stable identity: an id synthesized per process would name a colliding segment.
    explicit SWEmuleChip(
        const SocDescriptor& soc_descriptor,
        std::optional<uint64_t> chip_uid = std::nullopt,
        uint32_t num_host_mem_channels = 0);
    ~SWEmuleChip() override;

    bool is_mmio_capable() const override { return false; }

    void start_device(uint32_t dram_membar_subchannel = 0) override;
    void close_device() override;

    TTDevice* get_tt_device() override;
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
    void set_cce_reset_vector(CoreCoord core, uint64_t reset_vector) override;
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

    // The emulated memory, as the emulator reaches it.
    uint32_t l1_size() const;
    uint64_t dram_bank_size() const;

    // The backing of a worker core in TRANSLATED coordinates, created on first use.
    tt_emule::Core* get_core(tt_xy_pair translated_core_xy);

    // The single backing of a DRAM channel, which every NOC endpoint of the channel reaches.
    tt_emule::Core* get_dram_channel_backing(uint32_t channel);

    // Pool slot of a worker core in TRANSLATED coordinates, or nullopt if it has none.
    std::optional<size_t> slot_of(tt_xy_pair translated_core_xy) const;

    // Slots in the worker pool; times the pool's slot size this is the shared segment's exact size.
    size_t num_pool_slots() const;

    // The harvesting masks as they name this chip's shared segment.
    uint64_t shm_harvest_mask() const;

    // The host address behind the NOC address of a live buffer from get_system_memory_allocator(), or nullptr. An
    // emulated core's access to host memory resolves through this.
    void* get_mapped_host_ptr(uint64_t noc_addr);

private:
    // Owned by tt_device_, which outlives every use through this chip.
    SWEmuleTTDeviceModel* emule_model_ = nullptr;
    std::unique_ptr<TTDevice> tt_device_;
};

}  // namespace tt::umd
