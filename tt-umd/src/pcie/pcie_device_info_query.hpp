// SPDX-FileCopyrightText: © 2026 Tenstorrent USA, Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/pcie/pcie_device_info.hpp"

namespace tt::umd {

// Shared by every protocol that serves a PcieInterface over a PCIDevice, so they report the same identity.
inline PcieDeviceInfo query_pcie_device_info(PCIDevice &pci_device) {
    const PciDeviceInfo info = pci_device.get_device_info();
    return PcieDeviceInfo{
        .domain = info.pci_domain,
        .bus = info.pci_bus,
        .device = info.pci_device,
        .function = info.pci_function,
        .subsystem_id = info.subsystem_id,
        .numa_node = pci_device.get_numa_node(),
        .physical_slot = info.physical_slot,
        .lane_count = info.get_current_link_width(),
        .iommu_enabled = pci_device.is_iommu_enabled(),
    };
}

}  // namespace tt::umd
