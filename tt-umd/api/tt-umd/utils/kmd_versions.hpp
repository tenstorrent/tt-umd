// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "tt-umd/utils/semver.hpp"

namespace tt::umd {

/** @brief Version of the installed kernel-mode driver, or 0.0.0 if none is loaded. */
SemVer get_kmd_version();

/**
 * The minimum KMD version that can be used to interact with Tenstorrent devices in UMD.
 */
inline constexpr SemVer KMD_MINIMUM_VERSION = SemVer(2, 0, 0);

/**
 * KMD version 2.2.0 introduced the TENSTORRENT_IOCTL_SET_NOC_CLEANUP IOCTL, which registers a NOC write the driver
 * performs when the file descriptor closes.
 */
inline constexpr SemVer KMD_NOC_CLEANUP = SemVer(2, 2, 0);

/**
 * KMD version 2.4.1 introduced architecture agnostic reset support. With the new IOCTL in KMD 2.4.1, by using the same
 * IOCTL UMD can now reset different architectures without needing to have architecture specific reset IOCTLs.
 */
inline constexpr SemVer KMD_ARCH_AGNOSTIC_RESET = SemVer{2, 4, 1};

/**
 * KMD version 2.6.0 introduced the TENSTORRENT_IOCTL_SET_POWER_STATE IOCTL for explicit per-client power domain
 * management. Opening the device with O_APPEND opts out of legacy mode, allowing idle devices to reduce power even
 * while application connections remain active.
 */
inline constexpr SemVer KMD_POWER_STATE = SemVer(2, 6, 0);

/**
 * KMD version 2.9.0 introduced read-only page pinning. The IOMMU mapping permits device reads while faulting device
 * writes, and allows device-readable mappings of read-only and shared file-backed memory.
 */
inline constexpr SemVer KMD_READ_ONLY_PAGE_PINNING = SemVer(2, 9, 0);

/**
 * KMD version 2.10.0 introduced the TENSTORRENT_IOCTL_EXPORT_TLB_DMABUF IOCTL, which exports an
 * allocated and configured TLB window as a Linux dma-buf fd for peer-to-peer PCIe DMA (e.g. RDMA
 * NIC import via ibv_reg_dmabuf_mr()).
 */
inline constexpr SemVer KMD_TLB_DMABUF_EXPORT = SemVer(2, 10, 0, 1);

/**
 * TENSTORRENT_IOCTL_EXPORT_TLB_DMABUF also requires the running kernel itself to be new enough
 * (Linux 5.8+), independent of the KMD version, since the ioctl relies on dma-buf facilities
 * introduced in that release.
 */
inline constexpr SemVer MIN_KERNEL_TLB_DMABUF_EXPORT = SemVer(5, 8, 0);

/**
 * KMD version 2.6.0 also started invalidating a device's PCIe BAR mappings on reset, so a stale
 * access raises SIGBUS instead of silently reading back stale data.
 */
inline constexpr SemVer KMD_RESET_MAPPING_INVALIDATION = SemVer(2, 6, 0);

/**
 * The minimum KMD version with which Galaxy devices support a PCIe link reset (secondary bus reset) ahead of the
 * IPMI reset.
 */
inline constexpr SemVer KMD_GALAXY_SECONDARY_BUS_RESET = SemVer(2, 7, 0);

/**
 * KMD version 2.13.0 reports whether device DMA is cache-coherent with the host (GET_DEVICE_INFO
 * TENSTORRENT_DEVICE_INFO_DMA_NONCOHERENT) and can map a DMA buffer bottom-up in the NOC window
 * (ALLOCATE_DMA_BUF_NOC_BOTTOM_UP). Older drivers report nothing, and UMD assumes coherent DMA.
 */
inline constexpr SemVer KMD_DMA_COHERENCE_INFO = SemVer(2, 13, 0);

/**
 * KMD version 2.14.0 introduced the TENSTORRENT_IOCTL_READ_EVENTS IOCTL, which delivers device event records raised
 * by firmware and by KMD.
 */
inline constexpr SemVer KMD_READ_EVENTS = SemVer(2, 14, 0);
}  // namespace tt::umd
