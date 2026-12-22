// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#ifndef TT_KMD_LIB_H_
#define TT_KMD_LIB_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Opaque handle to a Tenstorrent PCIe device.
 */
typedef struct tt_device_t tt_device_t;

/**
 * @brief Opaque handle to a TLB window.
 *
 * A TLB window is a fixed size aperture in the host address space that is
 * mappable to a device NOC (Network on Chip) location.
 */
typedef struct tt_tlb_t tt_tlb_t;

/**
 * @brief Opaque handle to a DMA mapping.
 *
 * A DMA mapping is host memory made device-accessible by the driver.
 */
typedef struct tt_dma_t tt_dma_t;

/**
 * @brief Configuration for a TLB window's mapping to the device NOC.
 *
 * These parameters control how memory operations on a TLB window are translated
 * into transactions on the device's NOC. See `tt_tlb_map()` for details.
 */
typedef struct tt_noc_addr_config_t {
    uint64_t addr;        /**< Local address aligned to the TLB window size */
    uint16_t x_end;       /**< X coord for unicast; rectangle end for multicast */
    uint16_t y_end;       /**< Y coord for unicast; rectangle end for multicast */
    uint16_t x_start;     /**< 0 for unicast; rectangle start for multicast */
    uint16_t y_start;     /**< 0 for unicast; rectangle start for multicast */
    uint8_t noc;          /**< 0 or 1 */
    uint8_t mcast;        /**< 1 to enable multicast */
    uint8_t ordering;     /**< Ordering semantics; see `enum tt_noc_ordering` */
    uint8_t static_vc;    /**< 1 to enable static virtual channel */
    uint8_t noncacheable; /**< 1 for non-cacheable accesses (AxCACHE 0 instead of 0xF) */
} tt_noc_addr_config_t;

/**
 * @brief Supported Tenstorrent device architectures.
 */
enum tt_device_arch {
    TT_DEVICE_ARCH_UNKNOWN = 0,
    TT_DEVICE_ARCH_WORMHOLE,
    TT_DEVICE_ARCH_BLACKHOLE,
    /**
     * Quasar, whichever chiplet combination the package is built from. One architecture ships as
     * several combinations and they all present the same PCI device id, so there is no per-package
     * value here.
     */
    TT_DEVICE_ARCH_QUASAR,

    /** One past the largest architecture, so a table indexed by this enum covers every one. */
    TT_DEVICE_ARCH_COUNT,
};

/**
 * @brief Queryable attributes of a Tenstorrent device.
 */
enum tt_device_attr {
    TT_DEVICE_ATTR_PCI_DOMAIN = 0,
    TT_DEVICE_ATTR_PCI_BUS = 1,
    TT_DEVICE_ATTR_PCI_DEVICE = 2,
    TT_DEVICE_ATTR_PCI_FUNCTION = 3,
    TT_DEVICE_ATTR_PCI_VENDOR_ID = 4,
    TT_DEVICE_ATTR_PCI_DEVICE_ID = 5,
    TT_DEVICE_ATTR_PCI_SUBSYSTEM_ID = 6,
    TT_DEVICE_ATTR_CHIP_ARCH = 7,
    TT_DEVICE_ATTR_NUM_1M_TLBS = 8,
    TT_DEVICE_ATTR_NUM_2M_TLBS = 9,
    TT_DEVICE_ATTR_NUM_16M_TLBS = 10,
    TT_DEVICE_ATTR_NUM_4G_TLBS = 11,
    TT_DEVICE_ATTR_PCI_SUBSYSTEM_VENDOR_ID = 12,
};

/**
 * @brief All queryable attributes of a Tenstorrent device.
 *
 * Retrieved in a single call via `tt_device_get_attrs()`. Each field
 * corresponds to a value of `enum tt_device_attr`.
 */
typedef struct tt_device_attrs_t {
    uint64_t pci_domain;              /**< TT_DEVICE_ATTR_PCI_DOMAIN */
    uint64_t pci_bus;                 /**< TT_DEVICE_ATTR_PCI_BUS */
    uint64_t pci_device;              /**< TT_DEVICE_ATTR_PCI_DEVICE */
    uint64_t pci_function;            /**< TT_DEVICE_ATTR_PCI_FUNCTION */
    uint64_t pci_vendor_id;           /**< TT_DEVICE_ATTR_PCI_VENDOR_ID */
    uint64_t pci_device_id;           /**< TT_DEVICE_ATTR_PCI_DEVICE_ID */
    uint64_t pci_subsystem_vendor_id; /**< TT_DEVICE_ATTR_PCI_SUBSYSTEM_VENDOR_ID */
    uint64_t pci_subsystem_id;        /**< TT_DEVICE_ATTR_PCI_SUBSYSTEM_ID */
    uint64_t chip_arch;               /**< TT_DEVICE_ATTR_CHIP_ARCH; see `enum tt_device_arch` */
    uint64_t num_1m_tlbs;             /**< TT_DEVICE_ATTR_NUM_1M_TLBS */
    uint64_t num_2m_tlbs;             /**< TT_DEVICE_ATTR_NUM_2M_TLBS */
    uint64_t num_16m_tlbs;            /**< TT_DEVICE_ATTR_NUM_16M_TLBS */
    uint64_t num_4g_tlbs;             /**< TT_DEVICE_ATTR_NUM_4G_TLBS */
} tt_device_attrs_t;

/**
 * @brief Queryable attributes of the Tenstorrent driver.
 */
enum tt_driver_attr {
    TT_DRIVER_API_VERSION = 0,
    TT_DRIVER_SEMVER_MAJOR = 1,
    TT_DRIVER_SEMVER_MINOR = 2,
    TT_DRIVER_SEMVER_PATCH = 3,
};

/**
 * @brief Caching modes for TLB windows mapped to the NOC.
 */
enum tt_tlb_cache_mode {
    TT_MMIO_CACHE_MODE_UC = 0, /**< Uncached; use for register accesses */
    TT_MMIO_CACHE_MODE_WC = 1, /**< Write Combined; use for memory accesses */
};

/**
 * @brief Ordering modes for NOC transactions.
 */
enum tt_noc_ordering {
    TT_NOC_ORDERING_RELAXED = 0,      /**< Relaxed (no read-after-write hazard) */
    TT_NOC_ORDERING_STRICT = 1,       /**< Full AXI ordering */
    TT_NOC_ORDERING_POSTED = 2,       /**< May have read-after-write hazard */
    TT_NOC_ORDERING_POSTED_STRICT = 3 /**< BH only, Unicast only */
};

/**
 * @brief Supported TLB window sizes.
 */
#define TT_TLB_SIZE_1M (1ULL << 20)  /**< 1 MiB TLB window (WH only) */
#define TT_TLB_SIZE_2M (1ULL << 21)  /**< 2 MiB TLB window (WH and BH) */
#define TT_TLB_SIZE_16M (1ULL << 24) /**< 16 MiB TLB window (WH only) */
#define TT_TLB_SIZE_4G (1ULL << 32)  /**< 4 GiB TLB window (BH only) */

/**
 * @brief Open a Tenstorrent device.
 *
 * @param chardev_path e.g. "/dev/tenstorrent/0"
 * @param out_dev Device handle
 * @param extra_flags Additional flags to pass to open(2), e.g. O_APPEND.
 */
int tt_device_open(const char* chardev_path, tt_device_t** out_dev, int extra_flags);

/**
 * @brief Close a Tenstorrent device.
 *
 * @param dev Device handle
 */
int tt_device_close(tt_device_t* dev);

/**
 * @brief Query device attributes.
 *
 * @param dev Device handle
 * @param attr Attribute to query
 * @param out_value Attribute value
 * @return 0 on success, error code on failure
 */
int tt_device_get_attr(tt_device_t* dev, enum tt_device_attr attr, uint64_t* out_value);

/**
 * @brief Query all device attributes at once.
 *
 * Retrieves every attribute in `enum tt_device_attr` with a single device
 * query, filling out `out_attrs`. This is more efficient than issuing a
 * separate `tt_device_get_attr()` call per attribute.
 *
 * @param dev Device handle
 * @param out_attrs Populated with the device's attributes on success
 * @return 0 on success, error code on failure
 */
int tt_device_get_attrs(tt_device_t* dev, tt_device_attrs_t* out_attrs);

/**
 * @brief Query driver attributes.
 *
 * @param dev Device handle; may be NULL for API version query
 * @param attr Attribute to query
 * @param out_value Attribute value
 * @return 0 on success, error code on failure
 */
int tt_driver_get_attr(tt_device_t* dev, enum tt_driver_attr attr, uint64_t* out_value);

/**
 * @brief Identifiers for a device's memory-mapped BAR resources.
 *
 * Each identifies one BAR resource exposed by the device in a specific caching
 * mode (UC = uncached, WC = write-combined).
 */
enum tt_bar_mapping_id {
    TT_BAR_MAPPING_UNUSED = 0,
    TT_BAR_MAPPING_RESOURCE0_UC = 1,
    TT_BAR_MAPPING_RESOURCE0_WC = 2,
    TT_BAR_MAPPING_RESOURCE1_UC = 3,
    TT_BAR_MAPPING_RESOURCE1_WC = 4,
    TT_BAR_MAPPING_RESOURCE2_UC = 5,
    TT_BAR_MAPPING_RESOURCE2_WC = 6,
};

/**
 * @brief A single BAR resource mapping.
 *
 * `id` is `TT_BAR_MAPPING_UNUSED` when the device did not report this mapping.
 */
typedef struct tt_bar_mapping_t {
    uint32_t id;   /**< Mapping identifier; see `enum tt_bar_mapping_id` */
    uint64_t base; /**< Offset to pass to mmap() on the device file descriptor */
    uint64_t size; /**< Size of the mapping in bytes */
} tt_bar_mapping_t;

/**
 * @brief The set of BAR resource mappings exposed by a device.
 *
 * Retrieved via `tt_device_query_bar_mappings()`. Any mapping the device does
 * not report is left zeroed, with its `id` equal to `TT_BAR_MAPPING_UNUSED`.
 */
typedef struct tt_bar_mappings_t {
    tt_bar_mapping_t resource0_uc;
    tt_bar_mapping_t resource0_wc;
    tt_bar_mapping_t resource1_uc;
    tt_bar_mapping_t resource1_wc;
    tt_bar_mapping_t resource2_uc;
    tt_bar_mapping_t resource2_wc;
} tt_bar_mappings_t;

/**
 * @brief Query the device's BAR resource mappings.
 *
 * Retrieves the base offsets and sizes of the device's memory-mapped BAR
 * resources. The returned `base` values are suitable as offsets to mmap() on
 * the device file descriptor.
 *
 * @param dev Device handle
 * @param out_mappings Populated with the device's BAR mappings on success
 * @return 0 on success, error code on failure
 */
int tt_device_query_bar_mappings(tt_device_t* dev, tt_bar_mappings_t* out_mappings);

/**
 * @brief Convenience function to read a 32-bit value from a device NOC address.
 *
 * Appropriate for reading device registers or memory.
 * Inefficient due to resource lifecycle management overhead.
 *
 * @param dev Device handle
 * @param x NOC0 x-coordinate
 * @param y NOC0 y-coordinate
 * @param addr NOC address
 * @param value Pointer to store the read value
 * @return int 0 on success, error code on failure
 */
int tt_noc_read32(tt_device_t* dev, uint8_t x, uint8_t y, uint64_t addr, uint32_t* value);

/**
 * @brief Convenience function to write a 32-bit value to a device NOC address.
 *
 * Appropriate for writing device registers or memory.
 * Inefficient due to resource lifecycle management overhead.
 *
 * @param dev Device handle
 * @param x NOC0 x-coordinate
 * @param y NOC0 y-coordinate
 * @param addr NOC address
 * @param value Value to write
 * @return int 0 on success, error code on failure
 */
int tt_noc_write32(tt_device_t* dev, uint8_t x, uint8_t y, uint64_t addr, uint32_t value);

/**
 * @brief Flags for use with tt_noc_read_scalar() and tt_noc_write_scalar().
 */
enum tt_noc_flags {
    /**
     * @brief Interpret the address as a system physical address.
     */
    TT_NOC_FLAG_NONE = 0,

    /**
     * @brief Interpret the address as device-local rather than as a system physical address.
     *
     * Only the device-local path reaches the translation and firewall configuration blocks, which
     * sit behind a different inbound aperture than ordinary targets. Architectures that do not
     * have a second aperture reject this flag.
     */
    TT_NOC_FLAG_KLA = (1U << 0),
};

/**
 * @brief Read one naturally aligned location through a kernel-owned window.
 *
 * On Quasar there is no TLB window for userspace to map: the kernel owns the only usable inbound
 * apertures and performs the access itself, so this is the access primitive rather than a
 * convenience over `tt_tlb_map()`. The address is flat -- the target core is folded into it by the
 * caller -- so no coordinate is passed.
 *
 * @param dev Device handle
 * @param addr Address to read; must be naturally aligned to @p width
 * @param value Receives the value, zero-extended to 64 bits
 * @param width Access width in bytes; must be 1, 2, 4 or 8
 * @param flags Bitmask of `TT_NOC_FLAG_*` values
 * @return int 0 on success, negative error code on failure
 */
int tt_noc_read_scalar(tt_device_t* dev, uint64_t addr, uint64_t* value, uint32_t width, uint32_t flags);

/**
 * @brief Write one naturally aligned location through a kernel-owned window.
 *
 * The counterpart of `tt_noc_read_scalar()`; see it for why this path exists.
 *
 * @param dev Device handle
 * @param addr Address to write; must be naturally aligned to @p width
 * @param value Value to write; only the low @p width bytes are used
 * @param width Access width in bytes; the widths tt_noc_read_scalar() accepts
 * @param flags Bitmask of `TT_NOC_FLAG_*` values
 * @return int 0 on success, negative error code on failure
 */
int tt_noc_write_scalar(tt_device_t* dev, uint64_t addr, uint64_t value, uint32_t width, uint32_t flags);

/**
 * @brief Convenience function for reading from the device NOC.
 *
 * Appropriate for reading device memory (L1/DRAM).
 * Inefficient due to resource lifecycle management overhead.
 *
 * @param dev Device handle
 * @param x NOC0 x-coordinate
 * @param y NOC0 y-coordinate
 * @param addr NOC address
 * @param dst Pointer to store the read data
 * @param len Number of bytes to read
 * @return int 0 on success, error code on failure
 */
int tt_noc_read(tt_device_t* dev, uint8_t x, uint8_t y, uint64_t addr, void* dst, size_t len);

/**
 * @brief Convenience function for writing to the device NOC.
 *
 * Appropriate for writing device memory (L1/DRAM).
 * Inefficient due to resource lifecycle management overhead.
 *
 * @param dev Device handle
 * @param x NOC0 x-coordinate
 * @param y NOC0 y-coordinate
 * @param addr NOC address
 * @param src Pointer to the data to write
 * @param len Number of bytes to write
 * @return int 0 on success, error code on failure
 */
int tt_noc_write(tt_device_t* dev, uint8_t x, uint8_t y, uint64_t addr, const void* src, size_t len);

/**
 * @brief Flags to control how a host memory buffer is mapped for device access.
 *
 * These flags are used with `tt_dma_map()` to control how a NOC address is
 * generated for the host memory buffer.
 *
 * `TT_DMA_FLAG_NOC` and `TT_DMA_FLAG_NOC_TOP_DOWN` are mutually exclusive.
 */
enum tt_dma_map_flags {
    /**
     * @brief Do not request a mapping in the device's NOC-to-host aperture.
     */
    TT_DMA_FLAG_NONE = 0,

    /**
     * @brief Requests a mapping in the device's NOC-to-host aperture, allocated
     * from the bottom up.
     *
     * This flag instructs the driver to reserve a region within the PCIe tile's
     * NOC-to-host address space, mapping it to the pinned host memory. The
     * driver allocates the lowest available address range within the aperture.
     *
     * This technique is intended for applications that have expectations about
     * the NOC address (i.e. hard-coded in device-side software). Because the
     * aperture is a shared resource among all clients, the application MUST
     * validate the address returned by `tt_dma_get_noc_addr()` to ensure it
     * matches its expectation.
     */
    TT_DMA_FLAG_NOC = 1 << 0,

    /**
     * @brief Requests a mapping in the device's NOC-to-host aperture, allocated
     * from the top down.
     *
     * This flag acts similarly to `TT_DMA_FLAG_NOC`, but allocates from the
     * highest available address range within the aperture.
     *
     * It is intended for tools and runtime components, allowing them to avoid
     * collisions with bottom-up application mappings. This separation is useful
     * on Wormhole devices due to their more constrained aperture. While this
     * flag is supported on Blackhole for consistency, its use is less critical
     * given Blackhole's larger address space.
     */
    TT_DMA_FLAG_NOC_TOP_DOWN = 1 << 1,

    /**
     * @brief Attests that the pages backing the buffer are physically
     * contiguous.
     *
     * When the system IOMMU is not active, the driver requires this attestation
     * to expose the buffer as a single contiguous physical (or NOC) address
     * range, e.g. for hugepages. It has no effect when an IOMMU is active.
     */
    TT_DMA_FLAG_CONTIGUOUS = 1 << 2,

    /**
     * @brief Restricts the mapping to device reads.
     *
     * Requires KMD 2.9.0 or newer and an active IOMMU. Device writes to this
     * mapping fault. This flag may be combined with either NOC mapping flag.
     */
    TT_DMA_FLAG_READ_ONLY = 1 << 3,
};

/**
 * @brief Pins a host memory buffer and maps it for device access.
 *
 * This function makes a region of host memory accessible to a Tenstorrent
 * device. It can be used to prepare a buffer for access by the hardware DMA
 * engine or by device-side software via NOC transactions. If the system IOMMU
 * is not active, the buffer must be physically contiguous.
 *
 * `TT_DMA_FLAG_NOC` or `TT_DMA_FLAG_NOC_TOP_DOWN` flags impose constraints:
 * WH:
 * - Per-buffer size: 0x1000 <= len <= 0xFFFE_0000
 * - Cumulative mapping size limit: 0xFFFE_0000
 * - Maximum mappings: 16 simultaneous
 * BH:
 * - Per-buffer size: 0x1000 <= len <= 0xFFFF_F000
 * - Maximum mappings: 16 simultaneous
 *
 * @param dev Device handle
 * @param addr Virtual address of memory to map; must be page-aligned
 * @param len Number of bytes; must be a multiple of the page size
 * @param flags Bitmask of flags from `enum tt_dma_map_flags`
 * @param out_dma On success, a handle for the pinned mapping
 * @return 0 on success, error code on failure
 */
int tt_dma_map(tt_device_t* dev, void* addr, size_t len, int flags, tt_dma_t** out_dma);

/**
 * @brief Unpins a previously mapped memory region.
 *
 * Releases all resources associated with the mapping.
 *
 * @param dev Device handle
 * @param dma DMA handle from `tt_dma_map()`
 * @return 0 on success, error code on failure
 */
int tt_dma_unmap(tt_device_t* dev, tt_dma_t* dma);

/**
 * @brief Gets the DMA address for a mapped memory region.
 *
 * The address will be an I/O Virtual Address (IOVA) if an IOMMU is active on
 * the system, or a physical address (PA) otherwise. The address is always
 * available and is suitable for programming the hardware PCIe DMA engine.
 *
 * @param dma DMA handle from `tt_dma_map()`
 * @param out_dma_addr DMA address (IOVA or PA) for PCIe DMA operations
 * @return 0 on success, error code on failure
 */
int tt_dma_get_dma_addr(tt_dma_t* dma, uint64_t* out_dma_addr);

/**
 * @brief Gets the NOC-accessible address for a mapped memory region.
 *
 * Returns the address that device-side software must use to access the pinned
 * host buffer via the NOC.
 *
 * @param dma DMA handle from `tt_dma_map()`
 * @param out_noc_addr NOC address for device-side software access
 * @return 0 on success, error code on failure
 */
int tt_dma_get_noc_addr(tt_dma_t* dma, uint64_t* out_noc_addr);

/**
 * @brief Returns the device's file descriptor, for submitting io_uring commands on it.
 *
 * The descriptor stays owned by the handle; do not close it.
 *
 * @param dev Device handle
 * @param out_fd File descriptor
 * @return 0 on success, error code on failure
 */
int tt_device_get_fd(tt_device_t* dev, int* out_fd);

/**
 * @brief io_uring command opcode (the SQE's cmd_op) of a counter wait.
 *
 * The command is an IORING_OP_URING_CMD SQE on the fd from `tt_device_get_fd()`, with a `tt_wait_counter_cmd_t` in
 * the SQE's command area. It completes once a little-endian 32-bit counter in one of the handle's DMA buffers (see
 * `tt_allocate_dma_buf()`) reaches a target, compared modulo 2^32. The driver checks the counter when the command
 * is submitted, on every interrupt from the device and at the timeout, so whatever advances the counter should raise
 * an MSI afterwards (see `tt_device_get_msi_target()`). Its CQE result is 0, -ETIMEDOUT, or another negative errno.
 */
#define TT_WAIT_COUNTER_URING_CMD_OP 0xFA21u

/** Longest timeout of a counter wait. */
#define TT_WAIT_COUNTER_MAX_TIMEOUT_MS 10000u

/**
 * @brief Payload of a counter wait command.
 */
typedef struct tt_wait_counter_cmd_t {
    uint8_t buf_index;   /**< DMA buffer of the handle that holds the counter. */
    uint8_t flags;       /**< Must be 0. */
    uint16_t reserved;   /**< Must be 0. */
    uint32_t offset;     /**< Byte offset of the counter in the buffer, a multiple of 4. */
    uint32_t target;     /**< Value the counter has to reach. */
    uint32_t timeout_ms; /**< Longest wait, 1..TT_WAIT_COUNTER_MAX_TIMEOUT_MS. */
} tt_wait_counter_cmd_t;

/**
 * @brief Returns where a device write raises one of the device's MSI vectors.
 *
 * A core on the device raises the interrupt by writing `data`, 4 bytes, to `address` upstream: on Blackhole, with a
 * NOC write to the PCIe tile at `address`, bit 60 clear. Without interrupt remapping the pair can change while the
 * driver is loaded, so read it right before handing it to the device.
 *
 * @param dev Device handle
 * @param vector MSI vector, from 0
 * @param out_address Address to write
 * @param out_data Value to write
 * @return 0 on success, -EOPNOTSUPP without MSI, other error code on failure
 */
int tt_device_get_msi_target(tt_device_t* dev, uint32_t vector, uint64_t* out_address, uint32_t* out_data);

/**
 * @brief Pins a host memory buffer and maps it for device access.
 *
 * This is a lower-level counterpart to `tt_dma_map()`. Unlike `tt_dma_map()`,
 * it does not allocate a `tt_dma_t` handle: the caller identifies the mapping
 * by its virtual address and size, and releases it via `tt_unpin_pages()` using
 * the same virtual address and size. This mirrors the driver's pin/unpin
 * interface directly and is intended for callers that track the buffer's
 * lifetime themselves.
 *
 * The function validates that `addr` is page-aligned and `len` is a multiple of
 * the page size, returning `-EINVAL` if not.
 *
 * @param dev Device handle
 * @param addr Virtual address of memory to pin; must be page-aligned
 * @param len Number of bytes; must be a multiple of the page size
 * @param flags Bitmask of flags from `enum tt_dma_map_flags`
 * @param out_dma_addr On success, the DMA address (IOVA or PA). May be NULL.
 * @param out_noc_addr On success, the NOC address. Only valid when a
 *                     `TT_DMA_FLAG_NOC*` flag is set. May be NULL.
 * @return 0 on success, -errno code on failure.
 */
int tt_pin_pages(tt_device_t* dev, void* addr, size_t len, int flags, uint64_t* out_dma_addr, uint64_t* out_noc_addr);

/**
 * @brief Unpins a previously pinned memory region.
 *
 * Releases the mapping created by `tt_pin_pages()`. The virtual address and
 * size must match those passed to `tt_pin_pages()`. Unpinning a subset of a
 * pinned buffer is not supported.
 *
 * @param dev Device handle
 * @param addr Virtual address originally passed to `tt_pin_pages()`
 * @param len Size originally passed to `tt_pin_pages()`
 * @return 0 on success, -errno code on failure.
 */
int tt_unpin_pages(tt_device_t* dev, void* addr, size_t len);

/**
 * @brief Allocates a driver-managed DMA buffer and maps it into the caller's
 * address space.
 *
 * Unlike `tt_dma_map()`/`tt_pin_pages()`, which make caller-provided host memory
 * accessible to the device, this asks the driver to allocate a physically
 * contiguous buffer and returns a host mapping of it. The buffer is identified
 * by `buf_index` and is released when the device handle is closed; the caller is
 * responsible for calling `munmap()` on `out_mapping` with `size` bytes.
 *
 * @param dev Device handle
 * @param buf_index Buffer slot in [0, TENSTORRENT_MAX_DMA_BUFS)
 * @param size Number of bytes to allocate and map
 * @param flags Bitmask of flags from `enum tt_dma_map_flags`; only
 *              `TT_DMA_FLAG_NOC` is honored
 * @param out_mapping On success, the host mapping of the buffer
 * @param out_dma_addr On success, the DMA address (IOVA or PA). May be NULL.
 * @param out_noc_addr On success, the NOC address. Only valid when
 *                     `TT_DMA_FLAG_NOC` is set. May be NULL.
 * @return 0 on success, error code on failure
 */
int tt_allocate_dma_buf(
    tt_device_t* dev,
    uint8_t buf_index,
    size_t size,
    int flags,
    void** out_mapping,
    uint64_t* out_dma_addr,
    uint64_t* out_noc_addr);

/**
 * @brief Allocates a TLB window.
 *
 * Quantities and sizes of TLB windows vary by device architecture:
 *
 * Wormhole:
 *   156x  1 MiB windows
 *    10x  2 MiB windows
 *    20x 16 MiB windows
 * Blackhole:
 *   202x  2 MiB windows
 *     8x  4 GiB windows
 *
 * The driver may reserve one or more TLB windows for internal use.
 *
 * @param dev Device handle
 * @param size 1, 2, or 16 MiB (WH); 2 MiB or 4 GiB (BH)
 * @param cache Caching attribute; see `enum tt_tlb_cache_mode`
 * @param out_tlb On success, a handle to the allocated TLB window
 * @return 0 on success, error code on failure
 */
int tt_tlb_alloc(tt_device_t* dev, size_t size, enum tt_tlb_cache_mode cache, tt_tlb_t** out_tlb);

/**
 * @brief Releases a TLB window.
 *
 * @param dev Device handle
 * @param tlb TLB window to release
 * @return 0 on success, error code on failure
 */
int tt_tlb_free(tt_device_t* dev, tt_tlb_t* tlb);

/**
 * @brief Get a pointer to the MMIO region of a TLB window.
 *
 * Loads/stores using this pointer will access the device NOC according to the
 * TLB window's configuration. Dereferencing the pointer after calling
 * `tt_tlb_free()` on the TLB handle will invoke undefined behavior.
 *
 * @param tlb TLB window handle from `tt_tlb_alloc()`
 * @param out_mmio Pointer to the MMIO region of the TLB window
 * @return 0 on success, error code on failure
 */
int tt_tlb_get_mmio(tt_tlb_t* tlb, void** out_mmio);

int tt_tlb_get_id(tt_tlb_t* tlb, uint32_t* out_id);

/**
 * @brief Maps a TLB window to a NOC endpoint.
 *
 * @param dev Device handle
 * @param tlb TLB window handle from `tt_tlb_alloc()`
 * @param config NOC address configuration
 * @return 0 on success, error code on failure
 */
int tt_tlb_map(tt_device_t* dev, tt_tlb_t* tlb, tt_noc_addr_config_t* config);

/**
 * @brief Maps a TLB window to a NOC endpoint.
 *
 * This is a convenience function for a common operation. See `tt_tlb_map()`.
 *
 * @param dev Device handle
 * @param tlb TLB window handle from `tt_tlb_alloc()`
 * @param x NOC0 x-coordinate
 * @param y NOC0 y-coordinate
 * @param addr Address in the tile; must be a multiple of the TLB size
 * @return 0 on success, error code on failure
 */
int tt_tlb_map_unicast(tt_device_t* dev, tt_tlb_t* tlb, uint8_t x, uint8_t y, uint64_t addr);

/**
 * @brief Export a TLB window as a dma-buf file descriptor for peer-to-peer PCIe DMA.
 *
 * The window must already be configured via `tt_tlb_map()` or `tt_tlb_map_unicast()`. The
 * returned fd is self-sufficient: it pins the window (and device) by refcount, so it survives
 * `tt_tlb_free()`, closing the device handle, and even device removal. The caller owns the fd
 * and must close() it when done; the window is returned to the allocation pool only once the
 * last export on it is released. Requires tt-kmd >= 2.10.0-rc1 and Linux 5.8+.
 *
 * The window must have been allocated on this same device handle; the driver checks that ownership.
 *
 * @param dev Device handle
 * @param tlb TLB window handle from `tt_tlb_alloc()`
 * @param offset Page-aligned byte offset within the window at which the export begins
 * @param size Page-aligned byte count to export; must be nonzero and not run past the end of the
 *             window
 * @param out_fd On success, the dma-buf file descriptor
 * @return 0 on success, error code on failure
 */
int tt_tlb_export_dmabuf(tt_device_t* dev, tt_tlb_t* tlb, uint64_t offset, uint64_t size, int* out_fd);

/**
 * @brief Power flags for use with tt_device_set_power_state().
 */
enum tt_power_flags {
    TT_POWER_FLAG_MAX_AI_CLK = (1U << 0),       /**< 1=Max AI Clock,  0=Min AI Clock */
    TT_POWER_FLAG_MRISC_PHY_WAKEUP = (1U << 1), /**< 1=PHY Wakeup,    0=PHY Powerdown */
    TT_POWER_FLAG_TENSIX_ENABLE = (1U << 2),    /**< 1=Enable Tensix, 0=Clock Gate Tensix */
    TT_POWER_FLAG_L2CPU_ENABLE = (1U << 3)      /**< 1=Enable L2CPU,  0=Clock Gate L2CPU */
};

/**
 * @brief Set per-client power state requirements for this device file descriptor.
 *
 * Declares the power requirements of this file descriptor to the driver.
 * The driver aggregates requirements across all open file descriptors,
 * applying bitwise OR for power_flags. When the file descriptor is closed,
 * its contribution is removed.
 *
 * Opening the device with O_APPEND opts out of legacy mode, allowing the
 * device to enter low-power idle states when no client holds power flags.
 *
 * @param dev         Device handle
 * @param power_flags Bitmask of TT_POWER_FLAG_* values
 * @param flags_count Number of low-order bits of power_flags the driver should treat as valid (0-15);
 *                    bits beyond this count are ignored by the driver
 * @return 0 on success, negative error code on failure
 */
int tt_device_set_power_state(tt_device_t* dev, uint16_t power_flags, uint8_t flags_count);

/**
 * @brief Map part of another device's BAR so `dev` can reach it by peer-to-peer PCIe DMA.
 *
 * The mapping lasts until `dev` is closed. It covers BAR bytes only: `dev` reaches whatever the peer's TLB window
 * over them points at, so keep that window allocated and aimed for as long as `dev` uses the mapping.
 *
 * @param dev    Device that will issue the DMA
 * @param peer   Device whose BAR is mapped; must be another device of the same class
 * @param bar    BAR index on the peer
 * @param offset Byte offset into the BAR
 * @param length Bytes to map; offset + length must stay within the BAR
 * @param out_dma_addr On success, the address `dev` uses to reach that range
 * @return 0 on success, negative error code on failure
 */
int tt_device_map_peer_bar(
    tt_device_t* dev, tt_device_t* peer, uint32_t bar, uint32_t offset, uint32_t length, uint64_t* out_dma_addr);

/**
 * @brief Register a NOC write the driver performs when this device handle's file descriptor closes.
 *
 * The write happens however the fd closes: tt_device_close(), process exit, or a crash. Requires
 * tt-kmd >= 2.2.0. The target must still be reachable when the write goes out, which can be after the
 * device has gone idle: an idle Blackhole clock-gates Tensix and L2CPU, and a write to them hangs it. For
 * such a target the handle must hold a power vote (opened without O_APPEND, or given one with
 * tt_device_set_power_state()). A DRAM core's L1 stays reachable when idle.
 *
 * @param dev  Device handle
 * @param x    X coordinate of the NOC tile to write to, passed to the NOC unchanged
 * @param y    Y coordinate of the NOC tile to write to, passed to the NOC unchanged
 * @param noc  NOC to write on; 0 or 1
 * @param addr NOC address to write to; must be 4-byte aligned
 * @param data Value to write
 * @return 0 on success, negative error code on failure
 */
int tt_device_set_noc_cleanup(tt_device_t* dev, uint8_t x, uint8_t y, uint8_t noc, uint64_t addr, uint32_t data);

/**
 * @brief Clear the NOC write registered with tt_device_set_noc_cleanup(), so closing the handle sends nothing.
 *
 * The handle keeps its pinned pages and power vote. Requires tt-kmd >= 2.2.0.
 *
 * @param dev Device handle
 * @return 0 on success, negative error code on failure
 */
int tt_device_clear_noc_cleanup(tt_device_t* dev);

/**
 * @brief Reset the given device. The device handle will be invalidated after a successful reset.
 *
 * @param dev Device handle; must not be NULL
 * @param reset_flags Reset flags.
 * @return 0 on success, negative error code on failure
 */
int tt_device_reset(tt_device_t* dev, uint32_t reset_flags);

/**
 * @brief Number of independent resource locks a device exposes.
 *
 * Valid lock indices are [0, TT_RESOURCE_LOCK_COUNT). Indices 0..15 are reserved
 * by convention for ERISC cores; use higher indices for other coordination.
 */
#define TT_RESOURCE_LOCK_COUNT 64

/**
 * @brief State bits reported by `tt_lock_test()`.
 */
enum tt_lock_state {
    TT_LOCK_STATE_HELD_BY_SELF = (1U << 0), /**< Held by this device handle */
    TT_LOCK_STATE_HELD_BY_ANY = (1U << 1),  /**< Held by some handle, possibly this one */
};

/**
 * @brief Attempts to acquire a device resource lock without blocking.
 *
 * A resource lock is a cross-process lock that lives in the driver, keyed by device and index. Any
 * process that can open the device's chardev contends over the same lock, with no shared host
 * filesystem required. The lock is owned by the device handle that acquired it, and the driver
 * releases every lock a handle holds when it is closed, so a crashed holder cannot leak it.
 *
 * The driver offers no timed acquire; build a bounded or blocking wait by polling this call.
 *
 * @param dev Device handle
 * @param index Lock index in [0, TT_RESOURCE_LOCK_COUNT)
 * @param out_acquired 1 if `dev` now holds the lock, 0 if another handle holds it
 * @return 0 on success, negative error code on failure. -ENODEV if a device reset invalidated the
 *         handle, in which case the caller must reopen the device to retry.
 */
int tt_lock_acquire(tt_device_t* dev, uint8_t index, int* out_acquired);

/**
 * @brief Releases a device resource lock.
 *
 * @param dev Device handle
 * @param index Lock index in [0, TT_RESOURCE_LOCK_COUNT)
 * @param out_was_held 1 if `dev` held the lock, 0 if it did not (e.g. a double release). May be NULL.
 * @return 0 on success, negative error code on failure. On -ENODEV the lock remains held until the
 *         device handle is closed.
 */
int tt_lock_release(tt_device_t* dev, uint8_t index, int* out_was_held);

/**
 * @brief Queries whether a device resource lock is held.
 *
 * Inherently racy - another handle may acquire or release the lock before the result is used - so
 * this is intended for diagnostics.
 *
 * @param dev Device handle
 * @param index Lock index in [0, TT_RESOURCE_LOCK_COUNT)
 * @param out_state Bitmask of `enum tt_lock_state`
 * @return 0 on success, negative error code on failure
 */
int tt_lock_test(tt_device_t* dev, uint8_t index, uint32_t* out_state);

/**
 * @brief One device event record, raised by firmware or by the driver.
 */
typedef struct tt_event_t {
    uint64_t seq;          /**< Driver sequence number; consecutive per device, starting at 0 when it is probed */
    uint64_t host_time_ns; /**< CLOCK_MONOTONIC when the driver received the record */
    uint64_t device_time;  /**< ARC reference clock since firmware boot, in 20 ns ticks; 0 for driver types */
    uint16_t type;         /**< Firmware type (below 0x8000), or one of `enum tt_event_type` */
    uint16_t source;       /**< For an event raised by a tile, its translated NOC coordinates x | y << 6 */
    uint32_t cause;        /**< Type-specific subcode */
    uint32_t data[4];      /**< Type-specific data; firmware records use data[0..2] */
} tt_event_t;

/**
 * @brief Event types raised by the driver itself. Firmware types are passed through uninterpreted.
 */
enum tt_event_type {
    TT_EVENT_TYPE_FW_EVENTS_LOST = 0x8000, /**< data[0]: number of firmware records lost */
};

/**
 * @brief Flags for `tt_device_read_events()`.
 */
enum tt_read_events_flags {
    /** Read from the oldest record the driver still keeps, rather than from where this handle left off. */
    TT_READ_EVENTS_FLAG_FROM_OLDEST = (1U << 0),
};

/**
 * @brief Reads the device event records this handle has not read yet, waiting up to a timeout for one.
 *
 * The driver keeps the most recent records of each device, and a device reset discards them all. Each
 * device handle reads them independently: it starts with the records that arrive after it was opened,
 * and each call continues where the previous one stopped.
 *
 * Returns immediately when records are available. Otherwise waits up to `timeout_ms` for one to arrive,
 * and reports a count of 0 if none does.
 *
 * Requires a tt-kmd with TENSTORRENT_IOCTL_READ_EVENTS; older drivers fail with -EINVAL.
 *
 * @param dev Device handle
 * @param events Buffer receiving up to `capacity` records, oldest first. May be NULL if `capacity` is 0.
 * @param capacity Number of records `events` can hold. 0 reads nothing and does not wait, which queries
 *                 `out_fw_attached` alone.
 * @param flags Bitmask of `enum tt_read_events_flags`
 * @param timeout_ms Longest time to wait for a record: 0 does not wait, a negative value waits indefinitely
 * @param wake_fd A file descriptor, such as an eventfd, that ends the wait early once it is readable; -1 for
 *                none. It is only polled, never read, so the caller decides when it stops being readable.
 * @param out_count Number of records written to `events`
 * @param out_lost Number of records the driver discarded before this handle read them, saturating at
 *                 UINT32_MAX. May be NULL.
 * @param out_fw_attached 1 if firmware publishes events, 0 if it does not, in which case only driver
 *                        records will appear. May be NULL.
 * @return 0 on success, including when the timeout expires; negative error code on failure. -EINTR if a
 *         signal interrupted the wait. -ECANCELED if `wake_fd` ended it. -ENODEV if a device reset or
 *         removal invalidated the handle.
 */
int tt_device_read_events(
    tt_device_t* dev,
    tt_event_t* events,
    uint32_t capacity,
    uint32_t flags,
    int timeout_ms,
    int wake_fd,
    uint32_t* out_count,
    uint32_t* out_lost,
    int* out_fw_attached);

/**
 * @brief Waits until any of several devices has event records its handle has not read yet.
 *
 * Use it to wait on several devices at once, then read each ready one with `tt_device_read_events()` and a
 * timeout of 0. A device whose handle a reset or removal invalidated also counts as ready, and that read
 * then fails with -ENODEV.
 *
 * Returns immediately when a device is ready. Otherwise waits up to `timeout_ms` for one to become ready,
 * and reports a count of 0 if none does. Only records past where each handle left off count, not the
 * older ones that TT_READ_EVENTS_FLAG_FROM_OLDEST reads.
 *
 * @param devices Device handles to wait on. May be NULL if `count` is 0.
 * @param count Number of handles in `devices`. 0 waits only for `wake_fd` or the timeout.
 * @param timeout_ms Longest time to wait: 0 does not wait, a negative value waits indefinitely
 * @param wake_fd A file descriptor, such as an eventfd, that ends the wait early once it is readable; -1 for
 *                none. Ready devices take priority over it. It is only polled, never read, so the caller
 *                decides when it stops being readable.
 * @param out_ready Receives `count` entries on success: 1 for each device that is ready, 0 for the others.
 *                  May be NULL if `count` is 0.
 * @param out_ready_count Number of ready devices; 0 when the timeout expires or the call fails
 * @return 0 on success, including when the timeout expires; negative error code on failure. -EINTR if a
 *         signal interrupted the wait. -ECANCELED if `wake_fd` is readable and no device is ready.
 */
int tt_device_wait_events(
    tt_device_t* const* devices,
    uint32_t count,
    int timeout_ms,
    int wake_fd,
    uint8_t* out_ready,
    uint32_t* out_ready_count);

#ifdef __cplusplus
}
#endif

#endif  // TT_KMD_LIB_H_
