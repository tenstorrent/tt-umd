// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd/system_memory/sysmem_manager.hpp"

#include <unistd.h>

#include <cstdint>

#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

std::unique_ptr<SysmemBuffer> SysmemManager::allocate_buffer(size_t size, bool bind_to_noc) {
    return allocate_sysmem_buffer(size, bind_to_noc);
}

std::unique_ptr<SysmemBuffer> SysmemManager::map_user_buffer(
    void *user_ptr, size_t size, bool bind_to_noc, DeviceBufferAccess device_access) {
    // Without an IOMMU the device sees physical addresses, and only memory within one page is sure to be
    // physically contiguous. Refuse anything larger here, since the pin alone accepts any contiguous memory.
    static const size_t page_size = sysconf(_SC_PAGESIZE);
    const size_t offset_in_page = reinterpret_cast<uintptr_t>(user_ptr) % page_size;
    UMD_ASSERT(
        is_user_buffer_mapping_supported() || size <= page_size - offset_in_page,
        error::RuntimeError,
        "This allocator can only map a user buffer that lies within one page; check "
        "is_user_buffer_mapping_supported() first.");
    return map_sysmem_buffer(user_ptr, size, bind_to_noc, device_access);
}

uint64_t SysmemManager::get_pcie_base_for_arch(tt::ARCH arch) {
    switch (arch) {
        case tt::ARCH::WORMHOLE_B0:
            return 0x800000000;
        case tt::ARCH::BLACKHOLE:
            return 4ULL << 58;
        default:
            return 0;
    }
}

bool SysmemManager::is_read_only_page_pinning_supported() const {
    // Managers without a PCI device behind them (simulation) cannot pin host pages at all.
    return pci_device_ != nullptr && pci_device_->is_read_only_page_pinning_supported();
}

}  // namespace tt::umd
