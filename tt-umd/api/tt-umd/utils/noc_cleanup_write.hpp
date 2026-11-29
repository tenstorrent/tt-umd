// SPDX-FileCopyrightText: © 2026 Tenstorrent USA, Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "tt-umd/types/core_coordinates.hpp"

struct tt_device_t;

namespace tt::umd {

// A NOC write KMD performs when this object's device handle closes: when the object is destroyed, or
// when the process dies without destroying it. Lets device-side software learn that its host client
// is gone, even after a crash.
//
// KMD keeps one cleanup write per handle, so each independent client needs its own instance and its own target.
// Owns a dedicated, close-on-exec device handle. A child forked without exec shares it, and then KMD
// writes only once the child has closed it too. The target stays reachable for the write even when the client's
// other handles close first.
class NocCleanupWrite {
public:
    // Registers a write of `data` to `addr` on `core` over NOC `noc` (0 or 1) of /dev/tenstorrent/<pci_device_num>.
    // `core` is in TRANSLATED coordinates on either NOC, as for a TLB window. `addr` must be 4-byte aligned. Throws
    // when `core` is not TRANSLATED, the device cannot be opened, KMD is older than 2.2.0, or KMD rejects the action.
    NocCleanupWrite(int pci_device_num, const CoreCoord& core, uint8_t noc, uint64_t addr, uint32_t data);
    ~NocCleanupWrite() noexcept;

    // Pins `size` bytes at page-aligned `addr` on this object's device handle and returns their DMA address. KMD
    // unpins them when the handle closes, after the cleanup write. The caller keeps the memory mapped until then.
    // Without an IOMMU, only physically contiguous memory can be pinned. Throws when KMD refuses.
    uint64_t pin(void* addr, size_t size);

    NocCleanupWrite(const NocCleanupWrite&) = delete;
    NocCleanupWrite& operator=(const NocCleanupWrite&) = delete;
    NocCleanupWrite(NocCleanupWrite&&) = delete;
    NocCleanupWrite& operator=(NocCleanupWrite&&) = delete;

private:
    std::string device_path_;
    tt_device_t* device_ = nullptr;
};

}  // namespace tt::umd
