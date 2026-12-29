/*
 * SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstdint>

#include "tt-umd/driver_atomics.hpp"
#include "tt-umd/pcie/pci_device.hpp"

namespace tt::umd {

// Marker the DMA engine writes into the completion flag when a transfer finishes. Any value works as long as it is
// not 0, which is what the flag is cleared to before each transfer.
inline constexpr uint32_t DMA_COMPLETION_VALUE = 0xfaca;

// Call right before programming the DMA engine. The engine reads the source data and writes the flag, so the host's
// stores to both must be visible to it before it starts.
inline void clear_dma_completion_flag(const DmaBuffer& dma_buffer) {
    *reinterpret_cast<volatile uint32_t*>(dma_buffer.completion) = 0;
    tt_driver_atomics::device_order_barrier();
}

// Once this returns true, the caller can read the data the engine wrote.
inline bool is_dma_completion_flag_set(const DmaBuffer& dma_buffer) {
    if (*reinterpret_cast<volatile uint32_t*>(dma_buffer.completion) != DMA_COMPLETION_VALUE) {
        return false;
    }
    // A weakly ordered host could otherwise satisfy the caller's reads of the data before the read of the flag.
    tt_driver_atomics::device_order_barrier();
    return true;
}

}  // namespace tt::umd
