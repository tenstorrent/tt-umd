/*
 * SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstddef>
#include <cstdint>

#include "tt-umd/tt_device/protocol/peer_dma_interface.hpp"
#include "tt-umd/types/io_window_config.hpp"

struct tt_device_t;
struct tt_tlb_t;

namespace tt::umd {

/**
 * PeerWindow over a 2 MiB TLB window of one Blackhole device, mapped for another device by the kernel driver.
 *
 * Holds kernel driver handles of its own on both devices rather than sharing the TTDevices' handles: the driver
 * frees a window when the handle that allocated it closes, but drops a peer mapping only when the initiator's
 * handle closes, so only handles this object controls let it remove the mapping before the window is freed
 * (tenstorrent/tt-kmd#328).
 */
class PciePeerWindow final : public PeerWindow {
public:
    // Aims a window of device target_id at target and maps [target.addr, target.addr + size) of it for device
    // initiator_id. The range must be host-page-aligned and lie within one 2 MiB-aligned 2 MiB block.
    PciePeerWindow(
        int target_id, int initiator_id, const TargetIoWindowConfig &target, IoOrdering ordering, size_t size);

    ~PciePeerWindow() override;

    uint64_t get_address() const override;

    void configure(const TargetIoWindowConfig &target, IoOrdering ordering) override;

private:
    // Closes the initiator's handle, dropping its mapping, before the window is freed.
    void release() noexcept;

    int target_id_;
    tt_device_t *target_dev_ = nullptr;
    tt_device_t *initiator_dev_ = nullptr;
    tt_tlb_t *window_ = nullptr;
    // The target's TLB configuration registers, to read back what the driver wrote to the window's.
    void *tlb_config_ = nullptr;
    // Where the mapped range starts within the window; fixed, since the mapping covers a fixed part of the BAR.
    uint64_t window_offset_ = 0;
    uint64_t address_ = 0;
};

}  // namespace tt::umd
