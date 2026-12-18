// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#include "tt-umd/io_window/io_window.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/tlb.hpp"

namespace tt::umd {

class SimulationTlbAllocator;
class TTSimCommunicator;

/**
 * IoWindow over a simulated TLB that uses TTSimCommunicator for memory access instead of direct pointer
 * dereferencing. This allows TLB operations to work with TTSim where the device memory is not mapped into
 * the user process.
 *
 * configure() honors no WindowFlags beyond the direction and accepts every ordering.
 */
class TTSimTlbWindow : public IoWindow {
public:
    /**
     * @param allocator Owns the TLB index @p tlb_id, which the window releases when destroyed.
     * @param size Size of the TLB in bytes; a power of two.
     */
    TTSimTlbWindow(
        std::shared_ptr<SimulationTlbAllocator> allocator,
        TTSimCommunicator* communicator,
        int tlb_id,
        size_t size,
        TlbMapping mapping);
    ~TTSimTlbWindow() noexcept override;
    TTSimTlbWindow(const TTSimTlbWindow&) = delete;
    TTSimTlbWindow& operator=(const TTSimTlbWindow&) = delete;

    void write16(uint64_t offset, uint16_t value) override;
    uint16_t read16(uint64_t offset) override;
    void write32(uint64_t offset, uint32_t value) override;
    uint32_t read32(uint64_t offset) override;
    void write64(uint64_t offset, uint64_t value) override;
    uint64_t read64(uint64_t offset) override;
    void write_block(uint64_t offset, const void* data, size_t size) override;
    void read_block(uint64_t offset, void* data, size_t size) override;
    void write_aligned(uint64_t offset, const void* data, size_t size) override;
    void read_aligned(uint64_t offset, void* data, size_t size) override;
    void configure(const TargetIoWindowConfig& config) override;
    void configure(const TargetIoWindowConfig& config, IoOrdering ordering) override;
    TargetIoWindowConfig get_target_config() const override;
    IoOrdering get_io_ordering() const override;
    size_t get_size() const override;
    HostMemoryCaching get_memory_caching_type() const override;

private:
    /**
     * Get the physical address for a TLB window offset.
     * This combines the TLB's base address with the given offset.
     */
    uint64_t get_physical_address(uint64_t offset) const;

    // Device address of window_offset bytes past the window base.
    uint64_t get_device_address(uint64_t window_offset) const;

    // Stores config, aligned to the TLB size, and programs the simulated TLB register with it.
    void apply_tlb_config(const tlb_data& config);

    void write_tlb_register() const;

    void release_tlb() noexcept;

    std::shared_ptr<SimulationTlbAllocator> allocator_;
    TTSimCommunicator* sim_communicator_;
    tt::ARCH arch_;
    int tlb_id_;
    size_t tlb_size_;
    TlbMapping tlb_mapping_;
    // Address of the TLB's mapping and of its configuration register; both stay 0 on Quasar, which has no TLBs.
    uint64_t tlb_base_ = 0;
    uint64_t tlb_reg_addr_ = 0;
    // local_offset is the byte address the TLB maps; it is divided by the TLB size only when programming the register.
    tlb_data tlb_config_{};
    // Distance from the TLB-size aligned address the entry maps to the window base.
    uint64_t offset_from_aligned_addr_ = 0;
    // The simulator serves every access synchronously, so any ordering is honored; the window reports the one it
    // was configured with.
    IoOrdering ordering_ = IoOrdering::STRICT;
};

}  // namespace tt::umd
