// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#include "tt-umd/io_window/io_window.hpp"
#include "tt-umd/pcie/tlb_handle.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/tlb.hpp"

namespace tt::umd {

// Forward declaration.
class TTSimCommunicator;

/**
 * IoWindow over a simulated TLB that uses TTSimCommunicator for memory access instead of direct pointer
 * dereferencing. This allows TLB operations to work with TTSim where the device memory is not mapped into
 * the user process.
 *
 * configure() honors no WindowFlags beyond the direction and accepts every ordering. get_size() is the TLB size
 * whatever address the window is configured to, as on SiliconTlbWindow.
 */
class TTSimTlbWindow : public IoWindow {
public:
    TTSimTlbWindow(std::unique_ptr<TlbHandle> handle, TTSimCommunicator* communicator);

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
    // Performs an access of size bytes at offset past the window base, calling access for each piece in one
    // TLB-size aligned range. unit_size is the width of one device access, which a TLB-size boundary must not split.
    template <typename Access>
    void access_mapped(uint64_t offset, size_t size, size_t unit_size, const Access& access);

    // Transfers size bytes, each piece in one simulator access; unit_size as for access_mapped().
    void write_units(uint64_t offset, const void* data, size_t size, size_t unit_size);
    void read_units(uint64_t offset, void* data, size_t size, size_t unit_size);

    // Access size bytes at mapping_offset past the aligned address the TLB currently maps; the range must lie
    // inside the mapping.
    void write_mapped(uint64_t mapping_offset, const void* data, size_t size);
    void read_mapped(uint64_t mapping_offset, void* data, size_t size);

    // Host physical address, in the simulated BAR, of mapping_offset bytes into the TLB's mapping.
    uint64_t get_physical_address(uint64_t mapping_offset) const;

    std::unique_ptr<TlbHandle> tlb_handle_;
    // The descriptor last configured, base address unaligned. The entry maps it moved to some TLB-size aligned
    // range, which an access past the base's own range changes; the window's target always comes from here.
    tlb_data config_;
    // Set while the entry is being reprogrammed, so one that failed midway is rewritten by the next access.
    bool mapping_unknown_ = false;
    // The simulated handle keeps no ordering, and the simulator serves every access synchronously, so any
    // ordering is honored; the window reports the one it was configured with.
    IoOrdering ordering_ = IoOrdering::STRICT;
    TTSimCommunicator* sim_communicator_;
};

}  // namespace tt::umd
