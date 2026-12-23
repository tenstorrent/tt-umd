/*
 * SPDX-FileCopyrightText: (c) 2025 Tenstorrent Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "tt-umd/system_memory/system_memory_allocator.hpp"
#include "tt-umd/system_memory/system_memory_buffer.hpp"
#include "tt-umd/types/arch.hpp"

namespace tt::umd {
class PCIDevice;

class SiliconSysmemManager : public SystemMemoryAllocator {
public:
    /**
     * @param pci_device Device the buffers are pinned for. Must outlive this manager and its buffers.
     * @param communication_id Identifier of that device, stamped into every buffer.
     */
    SiliconSysmemManager(PCIDevice* pci_device, int communication_id);

    ~SiliconSysmemManager() override;

    // Without an IOMMU each buffer is one 1 GB hugepage, so the size must be at most 1 GB.
    std::unique_ptr<SystemMemoryBuffer> allocate_buffer(size_t size, bool bind_to_noc = false) override;

    std::unique_ptr<SystemMemoryBuffer> map_user_buffer(
        void* user_ptr,
        size_t size,
        bool bind_to_noc = false,
        DeviceBufferAccess device_access = DeviceBufferAccess::READ_WRITE) override;

    int get_communication_id() const override { return communication_id_; }

    std::optional<size_t> get_max_buffer_count(size_t size) const override;

    uint64_t get_noc_base() const override { return pcie_base_; }

    bool is_read_only_page_pinning_supported() const override;

    bool is_user_buffer_mapping_supported() const override;

    // PCIDevice::uses_uncached_sysmem(): on DMA-non-coherent hosts channel memory is one uncached KMD DMA buffer.
    bool uses_uncached_memory() const override;

    /**
     * Allocates the memory of host memory channel `channel`, bound to the NOC. With an IOMMU, size may also cover the
     * channels after it, so one buffer can back several channels. Without an IOMMU it is the device's hugepage for
     * that channel, the same page every process using the device maps for that channel, so size must be at most 1 GB.
     * With uncached memory only channel 0 exists, and its buffer may be smaller than size (see
     * allocate_kmd_dma_channel()).
     */
    std::unique_ptr<SystemMemoryBuffer> allocate_channel_buffer(uint32_t channel, size_t size);

private:
    /**
     * Pins buffer_va for the device and wraps it in a SystemMemoryBuffer.
     *
     * release_backing_memory is what distinguishes the two allocation paths: it frees the pages for a buffer
     * this manager allocated, and is empty for one mapped from a caller's pointer. hugepage says buffer_va lies
     * in one physically contiguous hugepage, so it can be bound to the NOC without an IOMMU.
     */
    std::unique_ptr<SystemMemoryBuffer> pin_and_wrap(
        void* buffer_va,
        size_t buffer_size,
        const bool bind_to_noc,
        DeviceBufferAccess device_access,
        SystemMemoryBuffer::Deleter release_backing_memory,
        const bool hugepage = false);

    /**
     * Channel memory for DMA-non-coherent hosts (uses_uncached_memory()): hugepages and IOMMU-pinned pages are
     * cacheable, so the device and host would see stale data. Channel 0 is instead one uncached KMD DMA buffer
     * (MAX_DMA_BUF_SIZE, 256 MiB, or size if smaller), mapped into the NOC window bottom-up at pcie_base_. There is no
     * memory for channels >= 1.
     *
     * Because it is uncached, host reads of device-written sysmem (completion queue, readback) are much slower than
     * on x86. This is expected until host cache maintenance (#3860) lands.
     *
     * The KMD cannot free a DMA buffer yet (FREE_DMA_BUF returns -EINVAL) or allocate the same index twice, so the
     * buffer (index 255) and its NOC window at pcie_base_ stay allocated until the device fd is closed. This manager
     * therefore allocates it once, on the first call, and hands the same memory out on later calls, so a chip can
     * be closed and started again. The returned SystemMemoryBuffer does not own it; the manager unmaps its view when
     * destroyed. A second SiliconSysmemManager on the same PCIDevice fails, on the allocation or on the pcie_base_
     * check.
     */
    std::unique_ptr<SystemMemoryBuffer> allocate_kmd_dma_channel(uint32_t channel, size_t size);
    void* kmd_dma_mapping_ = nullptr;
    uint64_t kmd_dma_address_ = 0;

    void print_file_contents(const std::string& filename, const std::string& hint = "");

    PCIDevice* pci_device_ = nullptr;
    int communication_id_ = -1;
    uint64_t pcie_base_ = 0;
};

}  // namespace tt::umd
