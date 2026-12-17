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

// Performs an access of size bytes that starts mapping_offset bytes past mapped_addr, the TLB-size aligned device
// address handle maps, by calling access(piece_mapping_offset, piece_start, piece_size) for each piece of it.
// piece_start counts bytes from the start of the access. An access inside the mapping is one piece and leaves the
// mapping untouched. One that runs past it is split at the TLB-size boundary, handle is remapped to the aligned
// range of each piece in turn, and is mapped back to mapped_addr afterwards, so the window reports and accesses
// the target it was configured to. unit_size is the device access width the pieces must not split (see
// validate_tlb_split()). If a piece fails, handle may be left mapping that piece's range until the window is
// next configured.
template <typename Access>
void access_tlb_mapping(
    TlbHandle& handle,
    uint64_t mapped_addr,
    uint64_t mapping_offset,
    size_t size,
    size_t unit_size,
    const Access& access) {
    const uint64_t tlb_size = handle.get_size();
    if (mapping_offset + size <= tlb_size) {
        access(mapping_offset, 0, size);
        return;
    }
    validate_tlb_split(mapping_offset, unit_size);

    tlb_data piece_config = handle.get_config();
    uint64_t current_addr = mapped_addr;
    for (size_t piece_start = 0; piece_start < size;) {
        const uint64_t piece_addr = mapped_addr + mapping_offset + piece_start;
        const uint64_t piece_aligned_addr = piece_addr & ~(tlb_size - 1);
        const size_t piece_size = std::min<uint64_t>(size - piece_start, piece_aligned_addr + tlb_size - piece_addr);
        if (piece_aligned_addr != current_addr) {
            piece_config.local_offset = piece_aligned_addr;
            handle.configure(piece_config);
            current_addr = piece_aligned_addr;
        }
        access(piece_addr - piece_aligned_addr, piece_start, piece_size);
        piece_start += piece_size;
    }
    if (current_addr != mapped_addr) {
        piece_config.local_offset = mapped_addr;
        handle.configure(piece_config);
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
