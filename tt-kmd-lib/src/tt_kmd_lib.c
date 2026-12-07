// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-kmd-lib/tt_kmd_lib.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>

#include "ioctl.h"
#include "tt-kmd-lib/pci_ids.h"

#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define DEBUG(fmt, ...)                                                        \
    do {                                                                       \
        fprintf(stderr, "%s:%d " fmt "\n", __FILE__, __LINE__, ##__VA_ARGS__); \
    } while (0)

/*
 * Quasar rows are zero because the kernel keeps its inbound apertures to itself there: the TLB
 * allocation ioctls refuse the request, so there is no window count to report.
 */
static uint64_t TLB_COUNT_1M[TT_DEVICE_ARCH_COUNT] = {
    [TT_DEVICE_ARCH_UNKNOWN] = 0,
    [TT_DEVICE_ARCH_WORMHOLE] = 156,
    [TT_DEVICE_ARCH_BLACKHOLE] = 0,
    [TT_DEVICE_ARCH_QUASAR] = 0,
};

static uint64_t TLB_COUNT_2M[TT_DEVICE_ARCH_COUNT] = {
    [TT_DEVICE_ARCH_UNKNOWN] = 0,
    [TT_DEVICE_ARCH_WORMHOLE] = 10,
    [TT_DEVICE_ARCH_BLACKHOLE] = 202,
    [TT_DEVICE_ARCH_QUASAR] = 0,
};

static uint64_t TLB_COUNT_16M[TT_DEVICE_ARCH_COUNT] = {
    [TT_DEVICE_ARCH_UNKNOWN] = 0,
    [TT_DEVICE_ARCH_WORMHOLE] = 20,
    [TT_DEVICE_ARCH_BLACKHOLE] = 0,
    [TT_DEVICE_ARCH_QUASAR] = 0,
};

static uint64_t TLB_COUNT_4G[TT_DEVICE_ARCH_COUNT] = {
    [TT_DEVICE_ARCH_UNKNOWN] = 0,
    [TT_DEVICE_ARCH_WORMHOLE] = 0,
    [TT_DEVICE_ARCH_BLACKHOLE] = 8,
    [TT_DEVICE_ARCH_QUASAR] = 0,
};

struct tt_device_t {
    int fd;
};

struct tt_tlb_t {
    uint32_t id;
    size_t size;
    void* mmio;
};

struct tt_dma_t {
    void* addr;    /* Virtual address */
    size_t len;    /* Bytes */
    uint64_t iova; /* I/O Virtual Address */
    uint64_t noc;  /* NOC address (inside EP PCIe tile) */
};

int tt_device_open(const char* chardev_path, tt_device_t** out_dev, int extra_flags) {
    struct tt_device_t* dev = calloc(1, sizeof(struct tt_device_t));

    if (!dev) {
        return -ENOMEM;
    }

    dev->fd = open(chardev_path, O_RDWR | O_CLOEXEC | extra_flags);
    if (dev->fd == -1) {
        int e = errno;
        free(dev);
        return -e;
    }

    *out_dev = dev;

    return 0;
}

int tt_device_close(tt_device_t* dev) {
    if (close(dev->fd) != 0) {
        return -errno;
    }

    free(dev);
    return 0;
}

int tt_device_get_attrs(tt_device_t* dev, tt_device_attrs_t* out_attrs) {
    struct tenstorrent_get_device_info get_device_info = {0};

    get_device_info.in.output_size_bytes = sizeof(get_device_info.out);

    if (ioctl(dev->fd, TENSTORRENT_IOCTL_GET_DEVICE_INFO, &get_device_info) != 0) {
        return -errno;
    }

    uint64_t arch = TT_DEVICE_ARCH_UNKNOWN;
    if (get_device_info.out.device_id == TT_BLACKHOLE_PCI_DEVICE_ID) {
        arch = TT_DEVICE_ARCH_BLACKHOLE;
    } else if (get_device_info.out.device_id == TT_WORMHOLE_PCI_DEVICE_ID) {
        arch = TT_DEVICE_ARCH_WORMHOLE;
    } else if (get_device_info.out.device_id == TT_QUASAR_PCI_DEVICE_ID) {
        arch = TT_DEVICE_ARCH_QUASAR;
    }

    out_attrs->pci_domain = get_device_info.out.pci_domain;
    out_attrs->pci_bus = get_device_info.out.bus_dev_fn >> 8;
    out_attrs->pci_device = (get_device_info.out.bus_dev_fn >> 3) & 0x1F;
    out_attrs->pci_function = get_device_info.out.bus_dev_fn & 0x07;
    out_attrs->pci_vendor_id = get_device_info.out.vendor_id;
    out_attrs->pci_device_id = get_device_info.out.device_id;
    out_attrs->pci_subsystem_vendor_id = get_device_info.out.subsystem_vendor_id;
    out_attrs->pci_subsystem_id = get_device_info.out.subsystem_id;
    out_attrs->chip_arch = arch;
    out_attrs->num_1m_tlbs = TLB_COUNT_1M[arch];
    out_attrs->num_2m_tlbs = TLB_COUNT_2M[arch];
    out_attrs->num_16m_tlbs = TLB_COUNT_16M[arch];
    out_attrs->num_4g_tlbs = TLB_COUNT_4G[arch];

    return 0;
}

int tt_device_get_attr(tt_device_t* dev, enum tt_device_attr attr, uint64_t* out_value) {
    tt_device_attrs_t attrs = {0};
    int ret = tt_device_get_attrs(dev, &attrs);
    if (ret != 0) {
        return ret;
    }

    switch (attr) {
        case TT_DEVICE_ATTR_PCI_DOMAIN:
            *out_value = attrs.pci_domain;
            break;
        case TT_DEVICE_ATTR_PCI_BUS:
            *out_value = attrs.pci_bus;
            break;
        case TT_DEVICE_ATTR_PCI_DEVICE:
            *out_value = attrs.pci_device;
            break;
        case TT_DEVICE_ATTR_PCI_FUNCTION:
            *out_value = attrs.pci_function;
            break;
        case TT_DEVICE_ATTR_PCI_VENDOR_ID:
            *out_value = attrs.pci_vendor_id;
            break;
        case TT_DEVICE_ATTR_PCI_DEVICE_ID:
            *out_value = attrs.pci_device_id;
            break;
        case TT_DEVICE_ATTR_PCI_SUBSYSTEM_VENDOR_ID:
            *out_value = attrs.pci_subsystem_vendor_id;
            break;
        case TT_DEVICE_ATTR_PCI_SUBSYSTEM_ID:
            *out_value = attrs.pci_subsystem_id;
            break;
        case TT_DEVICE_ATTR_CHIP_ARCH:
            *out_value = attrs.chip_arch;
            break;
        case TT_DEVICE_ATTR_NUM_1M_TLBS:
            *out_value = attrs.num_1m_tlbs;
            break;
        case TT_DEVICE_ATTR_NUM_2M_TLBS:
            *out_value = attrs.num_2m_tlbs;
            break;
        case TT_DEVICE_ATTR_NUM_16M_TLBS:
            *out_value = attrs.num_16m_tlbs;
            break;
        case TT_DEVICE_ATTR_NUM_4G_TLBS:
            *out_value = attrs.num_4g_tlbs;
            break;
        default:
            return -EINVAL;
    }

    return 0;
}

int tt_driver_get_attr(tt_device_t* dev, enum tt_driver_attr attr, uint64_t* out_value) {
    struct tenstorrent_get_driver_info get_driver_info = {0};
    get_driver_info.in.output_size_bytes = sizeof(get_driver_info.out);

    /* OK to call with NULL dev, but can't return semver without a device. */
    if (dev) {
        if (ioctl(dev->fd, TENSTORRENT_IOCTL_GET_DRIVER_INFO, &get_driver_info) != 0) {
            return -errno;
        }
    }

    switch (attr) {
        case TT_DRIVER_API_VERSION:
            *out_value = TENSTORRENT_DRIVER_VERSION;
            return 0;
        case TT_DRIVER_SEMVER_MAJOR:
            *out_value = get_driver_info.out.driver_version_major;
            return dev ? 0 : -ENODEV;
        case TT_DRIVER_SEMVER_MINOR:
            *out_value = get_driver_info.out.driver_version_minor;
            return dev ? 0 : -ENODEV;
        case TT_DRIVER_SEMVER_PATCH:
            *out_value = get_driver_info.out.driver_version_patch;
            return dev ? 0 : -ENODEV;
        default:
            return -EINVAL;
    }

    return 0;
}

int tt_device_query_bar_mappings(tt_device_t* dev, tt_bar_mappings_t* out_mappings) {
    struct {
        struct tenstorrent_query_mappings query_mappings;
        struct tenstorrent_mapping mapping_array[8];
    } mappings;

    memset(&mappings, 0, sizeof(mappings));
    mappings.query_mappings.in.output_mapping_count = 8;

    if (ioctl(dev->fd, TENSTORRENT_IOCTL_QUERY_MAPPINGS, &mappings.query_mappings) != 0) {
        return -errno;
    }

    memset(out_mappings, 0, sizeof(*out_mappings));

    for (unsigned int i = 0; i < mappings.query_mappings.in.output_mapping_count; i++) {
        struct tenstorrent_mapping* m = &mappings.mapping_array[i];
        tt_bar_mapping_t* dst = NULL;

        switch (m->mapping_id) {
            case TENSTORRENT_MAPPING_RESOURCE0_UC:
                dst = &out_mappings->resource0_uc;
                dst->id = TT_BAR_MAPPING_RESOURCE0_UC;
                break;
            case TENSTORRENT_MAPPING_RESOURCE0_WC:
                dst = &out_mappings->resource0_wc;
                dst->id = TT_BAR_MAPPING_RESOURCE0_WC;
                break;
            case TENSTORRENT_MAPPING_RESOURCE1_UC:
                dst = &out_mappings->resource1_uc;
                dst->id = TT_BAR_MAPPING_RESOURCE1_UC;
                break;
            case TENSTORRENT_MAPPING_RESOURCE1_WC:
                dst = &out_mappings->resource1_wc;
                dst->id = TT_BAR_MAPPING_RESOURCE1_WC;
                break;
            case TENSTORRENT_MAPPING_RESOURCE2_UC:
                dst = &out_mappings->resource2_uc;
                dst->id = TT_BAR_MAPPING_RESOURCE2_UC;
                break;
            case TENSTORRENT_MAPPING_RESOURCE2_WC:
                dst = &out_mappings->resource2_wc;
                dst->id = TT_BAR_MAPPING_RESOURCE2_WC;
                break;
            default:
                continue;
        }

        dst->base = m->mapping_base;
        dst->size = m->mapping_size;
    }

    return 0;
}

int tt_device_map_bar(tt_device_t* dev, enum tt_bar_mapping_id id, uint64_t offset, size_t size, void** out_ptr) {
    if (dev == NULL || out_ptr == NULL) {
        return -EINVAL;
    }

    tt_bar_mappings_t mappings;
    int ret = tt_device_query_bar_mappings(dev, &mappings);
    if (ret != 0) {
        return ret;
    }

    const tt_bar_mapping_t* all[] = {
        &mappings.resource0_uc,
        &mappings.resource0_wc,
        &mappings.resource1_uc,
        &mappings.resource1_wc,
        &mappings.resource2_uc,
        &mappings.resource2_wc,
    };
    const tt_bar_mapping_t* mapping = NULL;
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        if (id != TT_BAR_MAPPING_UNUSED && all[i]->id == (uint32_t)id) {
            mapping = all[i];
        }
    }
    if (mapping == NULL) {
        return -ENODEV;
    }
    if (size == 0 || offset % (uint64_t)getpagesize() != 0 || offset > mapping->size || size > mapping->size - offset) {
        return -EINVAL;
    }

    void* ptr = mmap(NULL, size, PROT_READ, MAP_SHARED, dev->fd, (off_t)(mapping->base + offset));
    if (ptr == MAP_FAILED) {
        return -errno;
    }
    *out_ptr = ptr;
    return 0;
}

int tt_device_unmap_bar(void* ptr, size_t size) {
    if (ptr == NULL) {
        return -EINVAL;
    }
    return munmap(ptr, size) == 0 ? 0 : -errno;
}

/* Fixed by the ioctl ABI; the vendored struct tenstorrent_noc_io states the same set. */
static bool is_supported_scalar_width(uint32_t width) { return width == 1 || width == 2 || width == 4 || width == 8; }

/*
 * The kernel enforces these same rules. Checking them here means a malformed request is reported
 * where the caller can see it, rather than as an EINVAL from an ioctl it did not issue directly.
 */
static int validate_scalar_noc_access(uint64_t addr, uint32_t width, uint32_t flags) {
    /* The inbound translation table's target-address field is 52 bits wide. */
    const uint64_t address_limit = (uint64_t)1 << 52;

    if (!is_supported_scalar_width(width)) {
        return -EINVAL;
    }

    if (addr % width != 0) {
        return -EINVAL;
    }

    if (addr > address_limit - width) {
        return -EINVAL;
    }

    if ((flags & ~(uint32_t)TT_NOC_FLAG_KLA) != 0) {
        return -EINVAL;
    }

    return 0;
}

static int scalar_noc_access(
    tt_device_t* dev, unsigned long request, uint64_t addr, uint64_t* value, uint32_t width, uint32_t flags) {
    struct tenstorrent_noc_io noc_io = {0};
    int ret = validate_scalar_noc_access(addr, width, flags);

    if (ret != 0) {
        return ret;
    }

    if (dev == NULL) {
        return -EINVAL;
    }

    noc_io.argsz = sizeof(noc_io);
    noc_io.flags = flags & TT_NOC_FLAG_KLA ? TENSTORRENT_NOC_FLAG_KLA : 0;
    noc_io.width = (uint8_t)width;
    noc_io.addr = addr;
    noc_io.value = *value;

    if (ioctl(dev->fd, request, &noc_io) != 0) {
        return -errno;
    }

    *value = noc_io.value;
    return 0;
}

int tt_noc_read_scalar(tt_device_t* dev, uint64_t addr, uint64_t* value, uint32_t width, uint32_t flags) {
    if (value == NULL) {
        return -EINVAL;
    }

    *value = 0;
    return scalar_noc_access(dev, TENSTORRENT_IOCTL_NOC_READ, addr, value, width, flags);
}

int tt_noc_write_scalar(tt_device_t* dev, uint64_t addr, uint64_t value, uint32_t width, uint32_t flags) {
    return scalar_noc_access(dev, TENSTORRENT_IOCTL_NOC_WRITE, addr, &value, width, flags);
}

int tt_noc_read32(tt_device_t* dev, uint8_t x, uint8_t y, uint64_t addr, uint32_t* value) {
    if (addr % 4 != 0) {
        return -EINVAL;
    }

    tt_tlb_t* tlb = NULL;
    int ret = tt_tlb_alloc(dev, TT_TLB_SIZE_2M, TT_MMIO_CACHE_MODE_UC, &tlb);
    if (ret != 0) {
        return ret;
    }

    uint64_t aligned_addr = addr & ~(tlb->size - 1);
    ret = tt_tlb_map_unicast(dev, tlb, x, y, aligned_addr);

    if (ret != 0) {
        tt_tlb_free(dev, tlb);
        return ret;
    }

    uint64_t offset = addr & (tlb->size - 1);
    *value = *(volatile uint32_t*)((uint8_t*)tlb->mmio + offset);

    tt_tlb_free(dev, tlb);
    return 0;
}

int tt_noc_write32(tt_device_t* dev, uint8_t x, uint8_t y, uint64_t addr, uint32_t value) {
    if (addr % 4 != 0) {
        return -EINVAL;
    }

    tt_tlb_t* tlb = NULL;
    int ret = tt_tlb_alloc(dev, TT_TLB_SIZE_2M, TT_MMIO_CACHE_MODE_UC, &tlb);
    if (ret != 0) {
        return ret;
    }

    uint64_t aligned_addr = addr & ~(tlb->size - 1);
    ret = tt_tlb_map_unicast(dev, tlb, x, y, aligned_addr);

    if (ret != 0) {
        tt_tlb_free(dev, tlb);
        return ret;
    }

    uint64_t offset = addr & (tlb->size - 1);
    *(volatile uint32_t*)((uint8_t*)tlb->mmio + offset) = value;

    tt_tlb_free(dev, tlb);
    return 0;
}

int tt_noc_read(tt_device_t* dev, uint8_t x, uint8_t y, uint64_t addr, void* dst, size_t len) {
    uint8_t* dst_ptr = (uint8_t*)dst;
    tt_tlb_t* tlb = NULL;
    int32_t ret;

    if (addr % 4 != 0 || len % 4 != 0) {
        return -EINVAL;
    }

    ret = tt_tlb_alloc(dev, TT_TLB_SIZE_2M, TT_MMIO_CACHE_MODE_WC, &tlb);
    if (ret != 0) {
        return ret;
    }

    while (len > 0) {
        uint64_t aligned_addr = addr & ~(tlb->size - 1);
        uint64_t offset = addr & (tlb->size - 1);
        size_t chunk_size = MIN(len, tlb->size - offset);
        uint8_t* src_ptr = (uint8_t*)tlb->mmio + offset;

        ret = tt_tlb_map_unicast(dev, tlb, x, y, aligned_addr);

        if (ret != 0) {
            tt_tlb_free(dev, tlb);
            return ret;
        }

        // Bounds check before copy: chunk_size is guaranteed to fit within tlb->size - offset.
        if (chunk_size > 0 && offset + chunk_size <= tlb->size) {
            memcpy(dst_ptr, src_ptr, chunk_size);
        } else {
            tt_tlb_free(dev, tlb);
            return -EINVAL;
        }

        dst_ptr += chunk_size;
        len -= chunk_size;
        addr += chunk_size;
    }

    tt_tlb_free(dev, tlb);

    return 0;
}

int tt_noc_write(tt_device_t* dev, uint8_t x, uint8_t y, uint64_t addr, const void* src, size_t len) {
    const uint8_t* src_ptr = (const uint8_t*)src;
    tt_tlb_t* tlb = NULL;
    int32_t ret;

    if (addr % 4 != 0 || len % 4 != 0) {
        return -EINVAL;
    }

    ret = tt_tlb_alloc(dev, TT_TLB_SIZE_2M, TT_MMIO_CACHE_MODE_WC, &tlb);
    if (ret != 0) {
        return ret;
    }

    while (len > 0) {
        uint64_t aligned_addr = addr & ~(tlb->size - 1);
        uint64_t offset = addr & (tlb->size - 1);
        size_t chunk_size = MIN(len, tlb->size - offset);
        uint8_t* dst_ptr = (uint8_t*)tlb->mmio + offset;

        ret = tt_tlb_map_unicast(dev, tlb, x, y, aligned_addr);

        if (ret != 0) {
            tt_tlb_free(dev, tlb);
            return ret;
        }

        // Bounds check before copy: chunk_size is guaranteed to fit within tlb->size - offset.
        if (chunk_size > 0 && offset + chunk_size <= tlb->size) {
            memcpy(dst_ptr, src_ptr, chunk_size);
        } else {
            tt_tlb_free(dev, tlb);
            return -EINVAL;
        }

        src_ptr += chunk_size;
        len -= chunk_size;
        addr += chunk_size;
    }

    tt_tlb_free(dev, tlb);

    return 0;
}

int tt_pin_pages(tt_device_t* dev, void* addr, size_t len, int flags, uint64_t* out_dma_addr, uint64_t* out_noc_addr) {
    int page_size = getpagesize();
    if ((uint64_t)addr % page_size != 0 || len % page_size != 0) {
        return -EINVAL;
    }

    struct {
        struct tenstorrent_pin_pages_in in;
        struct tenstorrent_pin_pages_out_extended out;
    } pin_pages;

    memset(&pin_pages, 0, sizeof(pin_pages));

    pin_pages.in.output_size_bytes = sizeof(pin_pages.out);
    pin_pages.in.virtual_address = (uint64_t)addr;
    pin_pages.in.size = len;
    pin_pages.in.flags = 0;

    if (flags & TT_DMA_FLAG_CONTIGUOUS) {
        pin_pages.in.flags |= TENSTORRENT_PIN_PAGES_CONTIGUOUS;
    }
    if (flags & TT_DMA_FLAG_NOC) {
        pin_pages.in.flags |= TENSTORRENT_PIN_PAGES_NOC_DMA;
    } else if (flags & TT_DMA_FLAG_NOC_TOP_DOWN) {
        pin_pages.in.flags |= TENSTORRENT_PIN_PAGES_NOC_TOP_DOWN;
    }
    if (flags & TT_DMA_FLAG_READ_ONLY) {
        pin_pages.in.flags |= TENSTORRENT_PIN_PAGES_READ_ONLY;
    }

    if (ioctl(dev->fd, TENSTORRENT_IOCTL_PIN_PAGES, &pin_pages) != 0) {
        return -errno;
    }

    if (out_dma_addr) {
        *out_dma_addr = pin_pages.out.physical_address;
    }

    if (out_noc_addr && (flags & (TT_DMA_FLAG_NOC | TT_DMA_FLAG_NOC_TOP_DOWN))) {
        *out_noc_addr = pin_pages.out.noc_address;
    }

    return 0;
}

int tt_unpin_pages(tt_device_t* dev, void* addr, size_t len) {
    struct tenstorrent_unpin_pages unpin = {0};
    unpin.in.virtual_address = (uint64_t)addr;
    unpin.in.size = len;

    if (ioctl(dev->fd, TENSTORRENT_IOCTL_UNPIN_PAGES, &unpin) != 0) {
        return -errno;
    }

    return 0;
}

int tt_dma_map(tt_device_t* dev, void* addr, size_t len, int flags, tt_dma_t** out_dma) {
    int page_size = getpagesize();
    if (len == 0 || len % page_size != 0 || addr == NULL || (uint64_t)addr % page_size != 0) {
        return -EINVAL;
    }

    struct tt_dma_t* dma = calloc(1, sizeof(struct tt_dma_t));

    if (!dma) {
        return -ENOMEM;
    }

    uint64_t noc = ~0ULL;
    int ret = tt_pin_pages(dev, addr, len, flags, &dma->iova, &noc);
    if (ret != 0) {
        free(dma);
        return ret;
    }

    dma->addr = addr;
    dma->len = len;
    dma->noc = noc;

    *out_dma = dma;

    return 0;
}

int tt_dma_unmap(tt_device_t* dev, tt_dma_t* dma) {
    int ret = tt_unpin_pages(dev, dma->addr, dma->len);
    if (ret != 0) {
        return ret;
    }

    free(dma);

    return 0;
}

int tt_dma_get_dma_addr(tt_dma_t* dma, uint64_t* out_dma_addr) {
    *out_dma_addr = dma->iova;
    return 0;
}

int tt_dma_get_noc_addr(tt_dma_t* dma, uint64_t* out_noc_addr) {
    if (dma->noc == ~0ULL) {
        return -EINVAL;
    }

    *out_noc_addr = dma->noc;
    return 0;
}

int tt_allocate_dma_buf(
    tt_device_t* dev,
    uint8_t buf_index,
    size_t size,
    int flags,
    void** out_mapping,
    uint64_t* out_dma_addr,
    uint64_t* out_noc_addr) {
    if (!dev || !out_mapping || size == 0) {
        return -EINVAL;
    }
    if (size > UINT32_MAX) {
        return -EINVAL;
    }
    *out_mapping = NULL;
    if (out_dma_addr) {
        *out_dma_addr = 0;
    }
    if (out_noc_addr) {
        *out_noc_addr = 0;
    }

    struct tenstorrent_allocate_dma_buf dma_buf = {0};
    dma_buf.in.requested_size = (uint32_t)size;
    dma_buf.in.buf_index = buf_index;
    dma_buf.in.flags = 0;

    if (flags & TT_DMA_FLAG_NOC) {
        dma_buf.in.flags |= TENSTORRENT_ALLOCATE_DMA_BUF_NOC_DMA;
    }

    if (ioctl(dev->fd, TENSTORRENT_IOCTL_ALLOCATE_DMA_BUF, &dma_buf) != 0) {
        return -errno;
    }

    void* mapping = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, dev->fd, dma_buf.out.mapping_offset);
    if (mapping == MAP_FAILED) {
        return -errno;
    }

    *out_mapping = mapping;

    if (out_dma_addr) {
        *out_dma_addr = dma_buf.out.physical_address;
    }

    if (out_noc_addr && (flags & TT_DMA_FLAG_NOC)) {
        *out_noc_addr = dma_buf.out.noc_address;
    }

    return 0;
}

int tt_tlb_alloc(tt_device_t* dev, size_t size, enum tt_tlb_cache_mode cache, tt_tlb_t** out_tlb) {
    struct tt_tlb_t* tlb = malloc(sizeof(struct tt_tlb_t));

    if (!tlb) {
        return -ENOMEM;
    }

    memset(tlb, 0, sizeof(struct tt_tlb_t));

    struct tenstorrent_allocate_tlb alloc_tlb = {0};
    alloc_tlb.in.size = size;

    if (ioctl(dev->fd, TENSTORRENT_IOCTL_ALLOCATE_TLB, &alloc_tlb) != 0) {
        int e = errno;
        free(tlb);
        return -e;
    }

    off_t offset = cache == TT_MMIO_CACHE_MODE_UC ? alloc_tlb.out.mmap_offset_uc : alloc_tlb.out.mmap_offset_wc;
    tlb->id = alloc_tlb.out.id;
    tlb->size = size;
    tlb->mmio = mmap(NULL, tlb->size, PROT_READ | PROT_WRITE, MAP_SHARED, dev->fd, offset);

    if (tlb->mmio == MAP_FAILED) {
        struct tenstorrent_free_tlb free_tlb = {0};
        int e = errno;
        free_tlb.in.id = tlb->id;
        if (ioctl(dev->fd, TENSTORRENT_IOCTL_FREE_TLB, &free_tlb) != 0) {
            fprintf(stderr, "Leaked TLB %u: after mmap failure: %s\n", tlb->id, strerror(errno));
        }

        free(tlb);
        errno = e;
        return -e;
    }

    *out_tlb = tlb;

    return 0;
}

int tt_tlb_free(tt_device_t* dev, tt_tlb_t* tlb) {
    int ret = 0;

    /* Unmap the userspace view of the TLB. This is required by the driver. */
    munmap(tlb->mmio, tlb->size);

    /* Tell the driver to release the backing hardware resource. */
    struct tenstorrent_free_tlb free_tlb = {0};
    free_tlb.in.id = tlb->id;
    if (ioctl(dev->fd, TENSTORRENT_IOCTL_FREE_TLB, &free_tlb) != 0) {
        ret = -errno;
    }

    free(tlb);

    return ret;
}

int tt_tlb_get_mmio(tt_tlb_t* tlb, void** out_mmio) {
    *out_mmio = tlb->mmio;
    return 0;
}

int tt_tlb_get_id(tt_tlb_t* tlb, uint32_t* out_id) {
    *out_id = tlb->id;
    return 0;
}

int tt_tlb_map(tt_device_t* dev, tt_tlb_t* tlb, tt_noc_addr_config_t* config) {
    struct tenstorrent_configure_tlb configure_tlb = {0};

    if (config->addr & (tlb->size - 1)) {
        return -EINVAL;
    }

    configure_tlb.in.id = tlb->id;
    configure_tlb.in.config.addr = config->addr;
    configure_tlb.in.config.x_end = config->x_end;
    configure_tlb.in.config.y_end = config->y_end;
    configure_tlb.in.config.x_start = config->x_start;
    configure_tlb.in.config.y_start = config->y_start;
    configure_tlb.in.config.noc = config->noc;
    configure_tlb.in.config.mcast = config->mcast;
    configure_tlb.in.config.ordering = config->ordering;
    configure_tlb.in.config.static_vc = config->static_vc;
    configure_tlb.in.config.noncacheable = config->noncacheable;

    if (ioctl(dev->fd, TENSTORRENT_IOCTL_CONFIGURE_TLB, &configure_tlb) != 0) {
        return -errno;
    }

    return 0;
}

int tt_tlb_map_unicast(tt_device_t* dev, tt_tlb_t* tlb, uint8_t x, uint8_t y, uint64_t addr) {
    struct tenstorrent_configure_tlb configure_tlb = {0};

    if (addr & (tlb->size - 1)) {
        return -EINVAL;
    }

    configure_tlb.in.id = tlb->id;
    configure_tlb.in.config.addr = addr;
    configure_tlb.in.config.x_end = x;
    configure_tlb.in.config.y_end = y;

    if (ioctl(dev->fd, TENSTORRENT_IOCTL_CONFIGURE_TLB, &configure_tlb) != 0) {
        return -errno;
    }

    return 0;
}

int tt_tlb_export_dmabuf(tt_device_t* dev, tt_tlb_t* tlb, uint64_t offset, uint64_t size, int* out_fd) {
    if (dev == NULL || tlb == NULL || out_fd == NULL) {
        return -EINVAL;
    }

    /* The driver rejects a zero size, an offset or size that is not page-aligned, or a range that
     * runs past the end of the window. */
    const uint64_t page_size = (uint64_t)getpagesize();
    if (offset > tlb->size || (offset % page_size) != 0 || size == 0 || (size % page_size) != 0 ||
        size > (tlb->size - offset)) {
        return -EINVAL;
    }

    struct tenstorrent_export_tlb_dmabuf export_dmabuf = {0};
    export_dmabuf.argsz = sizeof(export_dmabuf);
    export_dmabuf.tlb_id = tlb->id;
    export_dmabuf.offset = offset;
    export_dmabuf.size = size;

    if (ioctl(dev->fd, TENSTORRENT_IOCTL_EXPORT_TLB_DMABUF, &export_dmabuf) != 0) {
        return -errno;
    }

    *out_fd = export_dmabuf.fd;

    return 0;
}

int tt_device_set_power_state(tt_device_t* dev, uint16_t power_flags, uint8_t flags_count) {
    // The validity field has only 4 bits for the flags count.
    if (flags_count > 0xF) {
        return -EINVAL;
    }

    struct tenstorrent_power_state ps = {0};
    ps.argsz = sizeof(ps);
    ps.flags = 0;
    ps.validity = (__u8)TT_POWER_VALIDITY(flags_count, 0);
    ps.power_flags = power_flags;

    if (ioctl(dev->fd, TENSTORRENT_IOCTL_SET_POWER_STATE, &ps) != 0) {
        return -errno;
    }

    return 0;
}

int tt_device_map_peer_bar(
    tt_device_t* dev, tt_device_t* peer, uint32_t bar, uint32_t offset, uint32_t length, uint64_t* out_dma_addr) {
    if (dev == NULL || peer == NULL || out_dma_addr == NULL) {
        return -EINVAL;
    }

    struct tenstorrent_map_peer_bar map = {0};
    map.in.peer_fd = peer->fd;
    map.in.peer_bar_index = bar;
    map.in.peer_bar_offset = offset;
    map.in.peer_bar_length = length;

    if (ioctl(dev->fd, TENSTORRENT_IOCTL_MAP_PEER_BAR, &map) != 0) {
        return -errno;
    }

    *out_dma_addr = map.out.dma_address;
    return 0;
}

int tt_device_set_noc_cleanup(tt_device_t* dev, uint8_t x, uint8_t y, uint8_t noc, uint64_t addr, uint32_t data) {
    if (dev == NULL) {
        return -EINVAL;
    }

    struct tenstorrent_set_noc_cleanup cleanup = {0};
    cleanup.argsz = sizeof(cleanup);
    cleanup.enabled = 1;
    cleanup.x = x;
    cleanup.y = y;
    cleanup.noc = noc;
    cleanup.addr = addr;
    cleanup.data = data;

    if (ioctl(dev->fd, TENSTORRENT_IOCTL_SET_NOC_CLEANUP, &cleanup) != 0) {
        return -errno;
    }

    return 0;
}

int tt_device_clear_noc_cleanup(tt_device_t* dev) {
    if (dev == NULL) {
        return -EINVAL;
    }

    struct tenstorrent_set_noc_cleanup cleanup = {0};
    cleanup.argsz = sizeof(cleanup);

    if (ioctl(dev->fd, TENSTORRENT_IOCTL_SET_NOC_CLEANUP, &cleanup) != 0) {
        return -errno;
    }

    return 0;
}

int tt_device_reset(tt_device_t* dev, uint32_t reset_flags) {
    struct tenstorrent_reset_device reset_info = {0};

    if (dev == NULL) {
        return -ENODEV;
    }

    reset_info.in.output_size_bytes = sizeof(reset_info.out);
    reset_info.in.flags = reset_flags;

    reset_info.out.output_size_bytes = 0;
    reset_info.out.result = 0;

    if (ioctl(dev->fd, TENSTORRENT_IOCTL_RESET_DEVICE, &reset_info) != 0) {
        return -errno;
    }

    return reset_info.out.result;
}

/* All three lock operations issue the same ioctl, differing only in the flag they pass and in how
 * they interpret out.value. */
static int lock_ctl(tt_device_t* dev, uint8_t index, uint32_t flags, uint8_t* out_value) {
    if (dev == NULL || index >= TT_RESOURCE_LOCK_COUNT) {
        return -EINVAL;
    }

    struct tenstorrent_lock_ctl ctl = {0};
    ctl.in.output_size_bytes = sizeof(ctl.out);
    ctl.in.flags = flags;
    ctl.in.index = index;

    if (ioctl(dev->fd, TENSTORRENT_IOCTL_LOCK_CTL, &ctl) != 0) {
        return -errno;
    }

    *out_value = ctl.out.value;

    return 0;
}

int tt_lock_acquire(tt_device_t* dev, uint8_t index, int* out_acquired) {
    if (out_acquired == NULL) {
        return -EINVAL;
    }

    uint8_t value = 0;
    int result = lock_ctl(dev, index, TENSTORRENT_LOCK_CTL_ACQUIRE, &value);
    if (result != 0) {
        return result;
    }

    *out_acquired = (value == 1);

    return 0;
}

int tt_lock_release(tt_device_t* dev, uint8_t index, int* out_was_held) {
    uint8_t value = 0;
    int result = lock_ctl(dev, index, TENSTORRENT_LOCK_CTL_RELEASE, &value);
    if (result != 0) {
        return result;
    }

    if (out_was_held != NULL) {
        *out_was_held = (value == 1);
    }

    return 0;
}

int tt_lock_test(tt_device_t* dev, uint8_t index, uint32_t* out_state) {
    if (out_state == NULL) {
        return -EINVAL;
    }

    uint8_t value = 0;
    int result = lock_ctl(dev, index, TENSTORRENT_LOCK_CTL_TEST, &value);
    if (result != 0) {
        return result;
    }

    /* The driver's value bits are laid out exactly as enum tt_lock_state. */
    *out_state = value;

    return 0;
}

/* Records are read straight into the caller's buffer, so the public record must match the ABI's. */
#define ASSERT_SAME_EVENT_FIELD(field)                                                          \
    _Static_assert(                                                                             \
        (offsetof(tt_event_t, field) == offsetof(struct tenstorrent_event, field)) &&           \
            (sizeof(((tt_event_t*)0)->field) == sizeof(((struct tenstorrent_event*)0)->field)), \
        "tt_event_t." #field " does not match struct tenstorrent_event")
_Static_assert(sizeof(tt_event_t) == sizeof(struct tenstorrent_event), "tt_event_t size mismatch");
ASSERT_SAME_EVENT_FIELD(seq);
ASSERT_SAME_EVENT_FIELD(host_time_ns);
ASSERT_SAME_EVENT_FIELD(device_time);
ASSERT_SAME_EVENT_FIELD(type);
ASSERT_SAME_EVENT_FIELD(source);
ASSERT_SAME_EVENT_FIELD(cause);
ASSERT_SAME_EVENT_FIELD(data);
_Static_assert(TT_EVENT_TYPE_FW_EVENTS_LOST == TENSTORRENT_EVENT_TYPE_FW_EVENTS_LOST, "driver event type mismatch");

static int read_events_ioctl(
    tt_device_t* dev, tt_event_t* events, uint32_t capacity, uint32_t flags, struct tenstorrent_read_events* read) {
    memset(read, 0, sizeof(*read));
    read->argsz = sizeof(*read);
    read->flags = (flags & TT_READ_EVENTS_FLAG_FROM_OLDEST) ? TENSTORRENT_READ_EVENTS_FROM_OLDEST : 0;
    read->capacity = capacity;
    read->events_ptr = (uint64_t)(uintptr_t)events;

    if (ioctl(dev->fd, TENSTORRENT_IOCTL_READ_EVENTS, read) != 0) {
        return -errno;
    }

    return 0;
}

int tt_device_read_events(
    tt_device_t* dev,
    tt_event_t* events,
    uint32_t capacity,
    uint32_t flags,
    int timeout_ms,
    int wake_fd,
    uint32_t* out_count,
    uint32_t* out_lost,
    int* out_fw_attached) {
    if ((dev == NULL) || ((events == NULL) && (capacity > 0)) || (out_count == NULL)) {
        return -EINVAL;
    }

    if ((flags & ~(uint32_t)TT_READ_EVENTS_FLAG_FROM_OLDEST) != 0) {
        return -EINVAL;
    }

    /* Read before waiting: poll() reports only records past this handle's cursor, so it misses the
     * older records that FROM_OLDEST rewinds to. */
    struct tenstorrent_read_events read;
    int ret = read_events_ioctl(dev, events, capacity, flags, &read);
    if (ret != 0) {
        return ret;
    }

    /* A read that found nothing skipped nothing either, so the second read's lost count is the whole
     * of it. */
    if ((read.count == 0) && (capacity > 0) && (timeout_ms != 0)) {
        /* poll() ignores an entry with a negative fd, so no wake_fd needs no special case. */
        struct pollfd pfds[2] = {{.fd = dev->fd, .events = POLLIN}, {.fd = wake_fd, .events = POLLIN}};
        int ready = poll(pfds, 2, (timeout_ms < 0) ? -1 : timeout_ms);
        if (ready < 0) {
            return -errno;
        }

        /* Any records that arrived meanwhile stay unread for the next call. */
        if ((pfds[1].revents & POLLIN) != 0) {
            return -ECANCELED;
        }

        /* A reset or removal also wakes poll(), and the read then fails with -ENODEV. */
        if (ready > 0) {
            ret = read_events_ioctl(dev, events, capacity, 0, &read);
            if (ret != 0) {
                return ret;
            }
        }
    }

    *out_count = read.count;
    if (out_lost != NULL) {
        *out_lost = read.lost;
    }
    if (out_fw_attached != NULL) {
        *out_fw_attached = (read.status & TENSTORRENT_READ_EVENTS_STATUS_FW_ATTACHED) != 0;
    }

    return 0;
}

int tt_device_wait_events(
    tt_device_t* const* devices,
    uint32_t count,
    int timeout_ms,
    int wake_fd,
    uint8_t* out_ready,
    uint32_t* out_ready_count) {
    if ((((devices == NULL) || (out_ready == NULL)) && (count > 0)) || (out_ready_count == NULL)) {
        return -EINVAL;
    }

    for (uint32_t i = 0; i < count; i++) {
        if (devices[i] == NULL) {
            return -EINVAL;
        }
    }

    *out_ready_count = 0;

    /* wake_fd takes the last entry. poll() ignores an entry with a negative fd, so no wake_fd needs no
     * special case. */
    struct pollfd* pfds = calloc((size_t)count + 1, sizeof(*pfds));
    if (pfds == NULL) {
        return -ENOMEM;
    }

    for (uint32_t i = 0; i < count; i++) {
        pfds[i].fd = devices[i]->fd;
        pfds[i].events = POLLIN;
    }
    pfds[count].fd = wake_fd;
    pfds[count].events = POLLIN;

    int ret = 0;
    int ready = poll(pfds, (nfds_t)count + 1, (timeout_ms < 0) ? -1 : timeout_ms);
    if (ready < 0) {
        ret = -errno;
    } else {
        /* A reset or removal reports POLLHUP or POLLERR rather than POLLIN, so any event counts. */
        uint32_t ready_count = 0;
        for (uint32_t i = 0; i < count; i++) {
            out_ready[i] = (pfds[i].revents != 0) ? 1 : 0;
            ready_count += out_ready[i];
        }
        *out_ready_count = ready_count;

        /* Ready devices win, leaving wake_fd readable to end the next wait. */
        if ((ready_count == 0) && ((pfds[count].revents & POLLIN) != 0)) {
            ret = -ECANCELED;
        }
    }

    free(pfds);
    return ret;
}
