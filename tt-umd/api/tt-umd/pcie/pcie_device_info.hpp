/*
 * SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstdint>
#include <optional>

namespace tt::umd {

// Identity and placement of a PCIe device: its bus/device/function address and where it sits in the host.
struct PcieDeviceInfo {
    uint16_t domain;
    uint16_t bus;
    uint16_t device;
    uint16_t function;
    uint16_t subsystem_id;               // Board-specific PCI subsystem device ID.
    int numa_node;                       // -1 if the system is non-NUMA.
    std::optional<int> physical_slot;    // nullopt if the platform does not report one.
    std::optional<uint32_t> lane_count;  // Lanes the link trained to, nullopt if it can't be determined.
    bool iommu_enabled;                  // Whether an IOMMU translates this device's accesses to host memory.
};

}  // namespace tt::umd
