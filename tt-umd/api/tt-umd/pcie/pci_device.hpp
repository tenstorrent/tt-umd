// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <fmt/format.h>

#include <cstdint>
#include <cstdio>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <tuple>
#include <utility>
#include <vector>

#include "tt-umd/pcie/silicon_tlb_handle.hpp"
#include "tt-umd/pcie/tlb_handle.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/host_memory.hpp"
#include "tt-umd/types/tlb.hpp"
#include "tt-umd/utils/semver.hpp"

struct tt_device_t;
struct tt_tlb_t;

namespace tt::umd {

// The architecture a Tenstorrent PCI device id names, or Invalid for an id UMD does not know.
tt::ARCH arch_from_pci_device_id(uint16_t device_id);

struct PciDeviceInfo {
    uint16_t vendor_id;
    uint16_t device_id;
    uint16_t subsystem_vendor_id;
    uint16_t subsystem_id;
    uint16_t pci_domain;
    uint16_t pci_bus;
    uint16_t pci_device;
    uint16_t pci_function;
    std::string pci_bdf;
    // Physical slot is not always available on the system.
    // It is added to PciDeviceInfo struct in order for tt-metal to be able to use it
    // for machine provisioning tool at the moment, it is not explicitly used by UMD.
    // TODO: We should think about proper place for this field to live, probably some of the higher layers.
    std::optional<int> physical_slot;
    // Device DMA does not snoop host CPU caches (KMD >= 2.13 reports it; false from older drivers).
    bool dma_noncoherent = false;

    tt::ARCH get_arch() const;

    /**
     * @return number of lanes the PCIe link trained to, or nullopt if it can't be determined
     */
    std::optional<uint32_t> get_current_link_width() const;
};

struct DmaBuffer {
    uint8_t *buffer = nullptr;
    uint8_t *completion = nullptr;
    size_t size = 0;

    uint64_t buffer_pa = 0;
    uint64_t completion_pa = 0;
};
/**
 * @brief Specifies the type of reset action for a Tenstorrent device.
 */
enum class TenstorrentResetDevice : uint32_t {
    /**
     * @brief Restores a device's saved configuration state after a reset.
     *
     * Used to write back previously saved configuration registers to return the
     * device to an operational state.
     */
    RESTORE_STATE = 0,

    /**
     * @brief Initiates a full PCIe link retraining (Hot Reset).
     *
     * A complete device reset that forces the PCIe link to re-establish its connection.
     */
    RESET_PCIE_LINK = 1,

    /**
     * @brief Triggers a software-initiated interrupt via a configuration write.
     *
     * Commands the device to generate an immediate interrupt by writing to a
     * control register.
     */
    CONFIG_WRITE = 2,

    /**
     * @brief Initiates a user-triggered device reset.
     *
     * Performs a reset operation initiated by user-level software to restore
     * the device to a known state.
     */
    USER_RESET = 3,

    /**
     * @brief Performs a complete ASIC reset.
     *
     * Resets the entire ASIC chip, restoring all internal logic and state
     * machines to their default state.
     */
    ASIC_RESET = 4,

    /**
     * @brief Resets the ASIC's DMC
     *
     * Specifically targets the device management controller.
     */
    ASIC_DMC_RESET = 5,

    /**
     * @brief Executes post-reset initialization procedures.
     *
     * Performs necessary cleanup and initialization tasks that must occur
     * after a device reset has completed.
     */
    POST_RESET = 6,
};

/**
 * Which address space a scalar NOC access names.
 *
 * Such an access carries no coordinate -- the address alone names its target -- so the aperture
 * the driver programs for it is what decides how that address is read.
 */
enum class NocAddressSpace {
    /** A system physical address, reached through the ordinary inbound aperture. */
    SystemPhysical,

    /**
     * A device-local address, reached through the second inbound aperture. Only that aperture
     * reaches the translation and firewall configuration blocks.
     */
    DeviceLocal,
};

class PCIDevice {
    const std::string device_path;  // Path to character device: /dev/tenstorrent/N
    const int pci_device_num;       // N in /dev/tenstorrent/N
    const PciDeviceInfo info;       // PCI device info
    const int numa_node;            // -1 if non-NUMA
    const uint8_t revision;         // PCI revision value from sysfs
    const tt::ARCH arch;            // e.g. Wormhole, Blackhole
    const SemVer kmd_version;       // KMD version
    int pci_device_file_desc = -1;  // Character device file descriptor, -1 until opened
    const bool iommu_enabled;       // Whether the system is protected from this device by an IOMMU
    DmaBuffer dma_buffer{};

public:
    /**
     * @return a list of integers corresponding to character devices in /dev/tenstorrent/
     */
    static std::vector<int> enumerate_devices();

    /**
     * @return a map of PCI device numbers (/dev/tenstorrent/N) to PciDeviceInfo
     */
    static std::map<int, PciDeviceInfo> enumerate_devices_info();

    /**
     * Returns the PCI device ID for the given UMD logical ID (index into enumerate_devices()).
     * @return PCI device ID, or std::nullopt if umd_logical_id is out of range.
     */
    static std::optional<int> get_pci_device_id(int umd_logical_id);

    /**
     * Read device information for the given device.
     * @param device_path Path to the character device (e.g. "/dev/tenstorrent/0").
     * @return PciDeviceInfo struct containing the device information.
     */
    static PciDeviceInfo read_device_info(const std::string &device_path);

    /**
     * Whether an IOMMU protects the host from the given device. Reads sysfs only, so callers that
     * just need the IOMMU state do not have to open the device.
     */
    static bool detect_iommu(const PciDeviceInfo &device_info);

    /**
     * PCI device constructor.
     *
     * Opens the character device file descriptor, reads device information from
     * sysfs, and maps device memory region(s) into the process address space.
     *
     * @param pci_device_number     N in /dev/tenstorrent/N
     */
    PCIDevice(int pci_device_number);

    /**
     * PCIDevice destructor.
     * Unmaps device memory and closes chardev file descriptor.
     */
    ~PCIDevice();

    PCIDevice(const PCIDevice &) = delete;       // copy
    void operator=(const PCIDevice &) = delete;  // copy assignment

    /**
     * @return PCI device info
     */
    PciDeviceInfo get_device_info() const { return info; }

    /**
     * @return which NUMA node this device is associated with, or -1 if non-NUMA
     */
    int get_numa_node() const { return numa_node; }

    /**
     * @return N in /dev/tenstorrent/N
     * TODO: target for removal; upper layers should not care about this.
     */
    int get_device_num() const { return pci_device_num; }

    /**
     * @return PCI device id
     */
    uint16_t get_pci_device_id() const { return info.device_id; }

    /**
     * @return PCI revision value from sysfs.
     * TODO: target for removal; upper layers should not care about this.
     */
    uint8_t get_pci_revision() const { return revision; }

    /**
     * @return what architecture this device is (e.g. Wormhole, Blackhole, etc.)
     */
    tt::ARCH get_arch() const { return arch; }

    /**
     * @return whether the system is protected from this device by an IOMMU
     */
    bool is_iommu_enabled() const { return iommu_enabled; }

    /**
     * Whether device DMA is coherent with host CPU caches. False on e.g. SpacemiT K3 (RISC-V), where pinned
     * cacheable host memory reads stale device writes even through an IOMMU; host<->device data must then live in
     * uncached KMD DMA buffers. This is what the KMD reports (KMD >= 2.13); with an older KMD it is always true.
     */
    bool is_dma_coherent() const;

    /**
     * Whether sysmem is the uncached KMD DMA buffer rather than cacheable hugepage/IOMMU memory. Code above UMD that
     * shares other cacheable host memory with the device (pinned buffers, sockets) should treat that memory as unsafe
     * when this is true. Today this is exactly !is_dma_coherent(); once host cache maintenance is available it is true
     * only on non-coherent hosts that cannot maintain caches from user space.
     *
     * Uncached sysmem is much slower to read from the host than cached memory on x86: host reads of device-written
     * data (completion queue, readback) cost far more. This is expected until host cache maintenance (#3860) lands.
     */
    bool uses_uncached_sysmem() const;

    /**
     * Allocate a KMD DMA buffer (dma_alloc_coherent: physically contiguous, uncached on non-coherent hosts) mapped
     * into the device's NOC-to-host window, bottom-up. Returns {mapping, dma_address, noc_address}; throws on failure.
     */
    std::tuple<void *, uint64_t, uint64_t> allocate_noc_dma_buffer(size_t size, uint8_t buf_index);

    /**
     * Map a buffer for hugepage access.
     *
     * @param buffer must be page-aligned
     * @param size must be a multiple of the page size
     * @return uint64_t Physical Address of hugepage.
     */
    uint64_t map_for_hugepage(void *buffer, size_t size);

    /**
     * Map a buffer so it is accessible by the device NOC.
     * @param buffer must be page-aligned
     * @param size must be a multiple of the page size
     * @param device_access READ_ONLY requires is_read_only_page_pinning_supported()
     * @return uint64_t NOC address, uint64_t PA or IOVA
     */
    std::pair<uint64_t, uint64_t> map_buffer_to_noc(
        void *buffer, size_t size, DeviceBufferAccess device_access = DeviceBufferAccess::READ_WRITE);

    /**
     * Map a hugepage so it is accessible by the device NOC.
     * @param hugepage 1G hugepage
     * @param size in bytes (OK to be smaller than the hugepage size)
     * @return uint64_t NOC address, uint64_t PA or IOVA
     */
    std::pair<uint64_t, uint64_t> map_hugepage_to_noc(void *hugepage, size_t size);

    /**
     * Map a buffer for DMA access by the device.
     *
     * Supports mapping physically-contiguous buffers (e.g. hugepages) for the
     * no-IOMMU case.
     *
     * @param buffer must be page-aligned
     * @param size must be a multiple of the page size
     * @param device_access READ_ONLY requires is_read_only_page_pinning_supported()
     * @return uint64_t PA (no IOMMU) or IOVA (with IOMMU) for use by the device
     */
    uint64_t map_for_dma(void *buffer, size_t size, DeviceBufferAccess device_access = DeviceBufferAccess::READ_WRITE);

    /**
     * @return whether this device and KMD support device-read-only host mappings
     */
    bool is_read_only_page_pinning_supported() const;

    /**
     * Access the device's DMA buffer.  This buffer is not guaranteed to exist.
     * It is the caller's responsibility to check if the buffer is valid and to
     * chunk the desired transfer size to fit within it.
     */
    DmaBuffer &get_dma_buffer() { return dma_buffer; }

    /**
     * Unmap a buffer that was previously mapped for DMA access.
     *
     * @param buffer must be page-aligned
     * @param size must be a multiple of the page size
     */
    void unmap_for_dma(void *buffer, size_t size);

    /**
     * Read KMD version installed on the system.
     */
    static SemVer read_kmd_version();

    /**
     * Read the running Linux kernel version (from uname(2)'s release field), as major.minor.patch.
     * The trailing distro suffix (e.g. "-91-generic") is dropped; only major/minor/patch are parsed.
     */
    static SemVer read_kernel_version();

    /**
     * Allocate TLB resource from KMD.
     *
     * @param tlb_size Size of the TLB caller wants to allocate.
     * @param mapping_type Type of TLB mapping to allocate (UC or WC).
     * @param verify_config Whether the handle should confirm each configure() reached the device
     *                      before returning; see TlbHandle's protected verify_config constructor.
     */
    std::unique_ptr<TlbHandle> allocate_tlb(
        const size_t tlb_size, const TlbMapping tlb_mapping = TlbMapping::UC, const bool verify_config = false);

    /**
     * Point a TLB window at the target described by tlb_config.
     *
     * @param tlb_index The TLB index/ID to configure
     * @param tlb_handle The window's driver handle. Required on architectures whose windows only
     *                   the driver can program; may be null on the others.
     * @param tlb_config The TLB configuration data. local_offset is a byte address aligned to the
     *                   window's size. On architectures whose windows only the driver can program,
     *                   the address is flat and already names its target, so a coordinate,
     *                   multicast, NOC selector, ordering, linking or virtual channel is refused,
     *                   and a noncacheable value wider than its one-bit field is refused rather
     *                   than truncated.
     * @param verify Read the register back and wait until it holds the written configuration before
     *               returning. MMIO writes are posted, so without this the mapping is not
     *               guaranteed live on return. Only needed when the next user of the window is not
     *               the host itself -- see TlbHandle's protected verify_config constructor. Costs a
     *               PCIe round trip. Ignored where the driver programs the window.
     */
    void configure_tlb(
        const uint32_t tlb_index, tt_tlb_t *tlb_handle, const tlb_data &tlb_config, const bool verify = false);

    /**
     * Read command byte.
     */
    static uint8_t read_command_byte(const int pci_device_num);

    /**
     * @brief Resets the specified Tenstorrent PCIe devices.
     *
     * @param pci_target_devices A set of PCI device identifiers to be reset. (/dev/tenstorrent/N)
     *                          Each identifier uniquely identifies a device on the PCI bus.
     * @param flag The type of reset operation to perform on the target devices.
     * @param ignore_failures Ignore any failures when sending reset ioctls.
     *
     * @note This is a blocking operation that may take time to complete depending
     *       on the number of devices and the reset type.
     */
    static void send_reset_ioctl_to_devices(
        const std::unordered_set<int> &pci_target_devices, TenstorrentResetDevice flag, bool ignore_failures = true);

    /**
     * Get the architecture of the PCIe device driver. The function enumerates PCIe devices on the system
     * and returns the architecture of the first device it finds. If no devices are found, returns Invalid architecture.
     * It also caches the value so subsequent calls are faster.
     */
    static tt::ARCH get_pcie_arch();

    /**
     * Checks if architecture-agnostic reset is supported by the device by checking the KMD version which enables this
     * feature.
     */
    static bool is_arch_agnostic_reset_supported();

    /**
     * Checks if exporting a TLB window as a dma-buf is supported: requires both a KMD version that
     * implements the export and a running kernel new enough for the dma-buf infrastructure it
     * relies on (Linux 5.8+).
     */
    static bool is_tlb_dmabuf_export_supported();

    /**
     * Checks if reading device events is supported by checking the KMD version which enables this feature.
     */
    static bool is_device_events_supported();

    /**
     * Allocate a dedicated TLB window, configure it per @p config, and export a range of it as a
     * dma-buf file descriptor for peer-to-peer PCIe DMA (e.g. import into an RDMA NIC via
     * ibv_reg_dmabuf_mr()). Traffic routes onto the NOC according to @p config.
     *
     * The returned fd is the unit of ownership and is self-sufficient: exporting pins the window
     * and the device by refcount, so the fd stays valid after this call releases the window, and
     * across closing this device or even device removal. The window returns to the allocation pool
     * only once the last export on it is released. The caller owns the fd and must close() it.
     *
     * @param window_size Size of the TLB window to allocate; must be a size this architecture
     *                    supports, and must be large enough to cover @p offset + @p size.
     * @param config NOC configuration for the window. config.local_offset must be aligned to
     *               @p window_size, since a window's NOC base is size-aligned.
     * @param offset Page-aligned byte offset within the window at which the export begins.
     * @param size Page-aligned byte count to export; must be nonzero.
     */
    int export_tlb_dmabuf(size_t window_size, const tlb_data &config, uint64_t offset, uint64_t size);

    /** Widths the scalar NOC path serves. The driver refuses anything wider. */
    static constexpr uint32_t MAX_SCALAR_NOC_WIDTH = 8;

    /**
     * Read one naturally aligned location, performed by the driver on this process's behalf.
     *
     * Wormhole and Blackhole let userspace map a translation window and dereference it, so nothing
     * above them needs this. Quasar does: the driver keeps the only usable inbound apertures,
     * programs one per access and performs the access itself, so a transfer there is built out of
     * these rather than out of loads and stores.
     *
     * @param addr Flat address, naturally aligned to @p width. Whatever selects the target -- a
     *             folded-in coordinate, or a device-local address -- is already part of it.
     * @param width Access width in bytes; 1, 2, 4 or 8.
     * @param space Which address space @p addr names.
     * @return The value read, zero-extended to 64 bits.
     * @throws error::RuntimeError if the driver refuses the access.
     */
    uint64_t noc_read_scalar(uint64_t addr, uint32_t width, NocAddressSpace space);

    /**
     * Write one naturally aligned location; the counterpart of noc_read_scalar(), which says why
     * this path exists.
     *
     * @param addr Flat address, naturally aligned to @p width.
     * @param value Value to write; only the low @p width bytes are used.
     * @param width Access width in bytes; 1, 2, 4 or 8.
     * @param space Which address space @p addr names.
     * @throws error::RuntimeError if the driver refuses the access.
     */
    void noc_write_scalar(uint64_t addr, uint64_t value, uint32_t width, NocAddressSpace space);

    /**
     * Whether the KMD power API can be used on this device (Blackhole with KMD >= 2.6.0).
     */
    bool supports_power_state_requests() const;

    /**
     * Updates the power flags this fd requests from the KMD power API (requires KMD >= 2.6.0).
     *
     * The KMD keeps one request per fd and each ioctl replaces it, so the full flag set is remembered here and
     * always sent: only the flags in `mask` change, so independent callers (clock vs. power domains) don't undo
     * each other regardless of call order. Flags start cleared (nothing requested) and are dropped when the fd
     * closes.
     *
     * @param mask TT_POWER_FLAG_* bits to update.
     * @param value New values for the bits in `mask`.
     * @returns False if power state management is unsupported (non-Blackhole device or KMD older than 2.6.0), in
     * which case nothing was requested; true otherwise.
     * @throws error::RuntimeError if the driver rejects the request; the remembered flags are left as they were.
     */
    bool update_power_flags(uint16_t mask, uint16_t value);

    /**
     * Get the tt_device handle for low-level operations.
     * @return Pointer to the tt_device handle
     */
    tt_device_t *get_tt_device_handle() const { return tt_device_handle; }

    /**
     * Get the TLB configuration space mapping.
     * @return Pointer to the TLB configuration space
     */
    void *get_tlb_config_space() const { return tlb_config_space; }

    // BAR0 base. UMD maps ARC memory to user space.
    void *bar0 = nullptr;
    // We only map 3MB of BAR0, which covers NOC2AXI access and ARC CSM memory.
    static constexpr size_t bar0_size = 3 * (1 << 20);
    // TLB configuration space size (4KB page).
    static constexpr size_t tlb_config_space_size = 4 * (1 << 10);

    void *bar2_uc = nullptr;
    size_t bar2_uc_size;

    uint32_t read_checking_offset;

private:
    // The power flags this fd last requested from the KMD, see update_power_flags(). Starts with nothing requested,
    // matching a freshly opened power aware fd, so a clock request alone never powers up the domains.
    uint16_t power_flags_ = 0;
    std::mutex power_flags_mutex_;

    /**
     * Closes the tt_device handle, the device file descriptor and every BAR mapping. Called by the
     * destructor, and by the constructor when it throws, so a partially constructed device leaks nothing.
     */
    void release_resources();

    /**
     * Runs everything after the constructor's member initializers: opening the tt_device handle
     * and mapping the BARs. Called only by the constructor.
     */
    void construct_resources();

    /**
     * Function will allocate PCIe DMA buffer that UMD uses for PCIe DMA transfers. To make the process of allocation
     * robust, allocation tries to allocate larger DMA buffers first and then shrinks the size until it reaches the
     * minimum size of single page. The idea behind this is that in of IOMMU being turned on, bigger buffers could be
     * allocated. In theory, bigger buffers should mean less DMA transfers and less overhead when performing PCIe DMA
     * operations.
     */
    void allocate_pcie_dma_buffer();

    /**
     * Tries to allocate a PCIe DMA buffer of the specified size when IOMMU is enabled on the system.
     * Uses PIN_PAGES IOCTL since ALLOCATE_DMA_BUF IOCTL has the upper limit on memory KMD can allocate for DMA
     * transactions.
     */
    bool try_allocate_pcie_dma_buffer_iommu(const size_t dma_buf_size);

    /**
     * Tries to allocate a PCIe DMA buffer of the specified size when IOMMU is not enabled on the system.
     * Uses ALLOCATE_DMA_BUF IOCTL which allocates physically contiguous memory for DMA transactions.
     */
    bool try_allocate_pcie_dma_buffer_no_iommu(const size_t dma_buf_size);

    /**
     * Get all device IDs without considering TT_VISIBLE_DEVICES environment variable.
     * @return vector of all available device IDs
     */
    static std::vector<int> get_all_device_ids();

    /**
     * Sort a list of device IDs by their PCI BDF (Bus:Device.Function) order.
     * Any IDs that cannot be mapped to a BDF are appended at the end in their original order.
     * @param pci_device_ids list of device IDs to sort
     * @return sorted device IDs
     */
    static std::vector<int> sort_ids_based_on_bdf(const std::vector<int> &pci_device_ids);

    /**
     * Get mapping of BDF to device ID without considering TT_VISIBLE_DEVICES environment variable.
     * @return map from BDF string to device ID
     */
    static std::map<std::string, int> get_bdf_to_device_id_map();

    static constexpr size_t bar0_mapping_offset = 509 * (1 << 20);

    tt_device_t *tt_device_handle = nullptr;

    // TLB configuration registers mapped space.
    void *tlb_config_space = nullptr;
};
}  // namespace tt::umd
