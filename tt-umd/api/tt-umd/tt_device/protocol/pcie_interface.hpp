/*
 * SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstdint>
#include <optional>

#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/power_state.hpp"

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
};

/**
 * @brief PCIe-specific device access: BAR register I/O and the device's PCI identity and placement.
 *
 * Exposes operations that are only meaningful for PCIe-connected devices.
 * Available from TTDevice::get_pcie_interface() when the active transport is PCIe.
 */
class PcieInterface {
public:
    virtual ~PcieInterface() = default;

    /**
     * @brief Writes a 32-bit value to a BAR-relative device address.
     * @param addr BAR-relative address.
     * @param data The 32-bit value to write.
     */
    virtual void bar_write32(uint32_t addr, uint32_t data) = 0;

    /**
     * @brief Reads a 32-bit value from a BAR-relative device address.
     * @param addr BAR-relative address.
     * @return uint32_t The value read.
     */
    virtual uint32_t bar_read32(uint32_t addr) = 0;

    /**
     * @brief Returns this device's PCI address and its placement in the host.
     *
     * A live query: lane_count reflects the link as currently trained, which can change after a retrain.
     */
    virtual PcieDeviceInfo get_device_info() const = 0;

    /**
     * @brief Returns the NUMA node associated with this PCIe device.
     * @return int NUMA node ID, or -1 if the system is non-NUMA.
     */
    virtual int get_numa_node() const { return get_device_info().numa_node; }

    /**
     * @brief Returns the number of lanes the PCIe link trained to.
     * @return std::optional<uint32_t> Lane count, or std::nullopt if it can't be determined.
     */
    virtual std::optional<uint32_t> get_lane_count() const { return get_device_info().lane_count; }

    /**
     * @brief Returns the motherboard slot this device sits in.
     * @return std::optional<int> Slot number, or std::nullopt if the platform does not report one.
     */
    virtual std::optional<int> get_physical_slot() const { return get_device_info().physical_slot; }

    /**
     * @brief Requests a hardware power domain state change through the kernel driver.
     *
     * A no-op on architectures or KMD versions without power state management.
     *
     * @param state The requested power state.
     */
    virtual void set_power_state(PowerState state) = 0;
};

}  // namespace tt::umd
