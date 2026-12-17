// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "tt-umd/pcie/tlb_handle.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/tlb.hpp"

// IoWindow logic shared by the TLB-backed windows (silicon, TTSim, RTL simulation). Each window keeps its own
// handle, offset into the mapping and flags; these work on those values so the windows agree on the contract.
namespace tt::umd {

// Programs handle with config moved down to the TLB-size aligned address the entry can map, and returns how
// far config.local_offset lies past it: the offset of the window base inside the mapping.
uint64_t configure_tlb_aligned(TlbHandle& handle, const tlb_data& config);

// Throws std::out_of_range unless [offset, offset + size) lies inside a window of window_size bytes.
void validate_tlb_window_range(uint64_t offset, size_t size, size_t window_size);

// Throws RuntimeError unless mapping_offset is a multiple of unit_size, so that a TLB-size boundary inside an
// access falls between two of its unit_size device accesses rather than through one.
void validate_tlb_split(uint64_t mapping_offset, size_t unit_size);

// Performs an access of size bytes at offset past the window base config.local_offset, by calling
// access(mapping_offset, piece_start, piece_size) for each piece of it that lies in one TLB-size aligned range, with
// handle mapping that range. piece_start counts bytes from the start of the access. config is the window's own
// descriptor, as configured; mapped_addr is the TLB-size aligned device address handle reports mapping now. handle
// is reprogrammed with config, moved to a piece's aligned range, only for a piece outside the range it maps, so a
// handle left elsewhere by an earlier access is corrected rather than trusted. handle is left on the range of the
// last piece rather than moved back, since the next access past the base's range, such as the next chunk of a
// bulk transfer, needs it there. unit_size is the device access width the pieces must not split (see
// validate_tlb_split()).
//
// mapping_unknown is the window's flag that the entry may not map what handle reports: it is held set while handle
// is reprogrammed, here or by the window's own configure, so a reprogram that throws, possibly after writing the
// entry, leaves it set and the next access reprograms instead of trusting mapped_addr.
template <typename Access>
void access_tlb_mapping(
    TlbHandle& handle,
    const tlb_data& config,
    uint64_t mapped_addr,
    bool& mapping_unknown,
    uint64_t offset,
    size_t size,
    size_t unit_size,
    const Access& access) {
    const uint64_t tlb_size = handle.get_size();
    const uint64_t addr = config.local_offset + offset;
    // Offset into the aligned range the access starts in, so only an access spanning two ranges is checked.
    const uint64_t mapping_offset = addr & (tlb_size - 1);
    if (mapping_offset + size > tlb_size) {
        validate_tlb_split(mapping_offset, unit_size);
    }

    tlb_data piece_config = config;
    for (size_t piece_start = 0; piece_start < size;) {
        const uint64_t piece_addr = addr + piece_start;
        const uint64_t piece_aligned_addr = piece_addr & ~(tlb_size - 1);
        const size_t piece_size = std::min<uint64_t>(size - piece_start, piece_aligned_addr + tlb_size - piece_addr);
        if (mapping_unknown || piece_aligned_addr != mapped_addr) {
            piece_config.local_offset = piece_aligned_addr;
            mapping_unknown = true;
            handle.configure(piece_config);
            mapping_unknown = false;
            mapped_addr = piece_aligned_addr;
        }
        access(piece_addr - piece_aligned_addr, piece_start, piece_size);
        piece_start += piece_size;
    }
}

// Throws RuntimeError naming operation unless offset and size are 4-byte aligned, as write_aligned() and
// read_aligned() require.
void validate_tlb_window_aligned(uint64_t offset, size_t size, std::string_view operation);

// Ordering configure(TargetIoWindowConfig) maps with: the strongest the window can provide, since asking for
// STRICT where the entry carries no ordering would record a guarantee the window never got.
IoOrdering default_tlb_ordering(bool carries_ordering);

// Translates an IoWindow request into the TLB descriptor for arch. Refuses (RuntimeError) a request without a
// NOC, any non-direction flag outside supported_flags, and any ordering but RELAXED when !carries_ordering.
tlb_data make_tlb_config(
    tt::ARCH arch,
    const TargetIoWindowConfig& config,
    IoOrdering ordering,
    WindowFlags supported_flags,
    bool carries_ordering);

// The target a window programmed with config reports. base_address is the device address of the window base;
// window_flags are the non-direction flags the window keeps, since the descriptor has no field for them.
TargetIoWindowConfig make_target_config(const tlb_data& config, uint64_t base_address, WindowFlags window_flags);

// Device address of window_offset bytes past the aligned address a simulated TLB handle maps. Simulated
// handles store local_offset in units of the TLB size, so it is scaled back here.
uint64_t simulated_tlb_device_address(const TlbHandle& handle, uint64_t window_offset);

IoOrdering get_tlb_ordering(const tlb_data& config);

HostMemoryCaching get_tlb_memory_caching(TlbMapping mapping);

}  // namespace tt::umd
