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

/**
 * @brief PCIe-specific device access: BAR register I/O and NUMA topology.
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
     * @brief Returns the NUMA node associated with this PCIe device.
     * @return int NUMA node ID, or -1 if the system is non-NUMA.
     */
    virtual int get_numa_node() const = 0;

    /**
     * @brief Returns the number of lanes the PCIe link trained to.
     * @return std::optional<uint32_t> Lane count, or std::nullopt if it can't be determined.
     */
    virtual std::optional<uint32_t> get_lane_count() const = 0;

    /**
     * @brief Returns the motherboard slot this device sits in.
     * @return std::optional<int> Slot number, or std::nullopt if the platform does not report one.
     */
    virtual std::optional<int> get_physical_slot() const = 0;

    /**
     * @brief Requests a hardware power domain state change through the kernel driver.
     *
     * A no-op on architectures or KMD versions without power state management.
     *
     * @param state The requested power state.
     */
    virtual void set_power_state(PowerState state) = 0;

    /**
     * @brief Requests the maximum or minimum AICLK through the kernel driver.
     *
     * Independent of set_power_state(): the driver keeps both requests, whichever order they are made in.
     *
     * @param max_aiclk True to request the maximum clock, false for the minimum.
     * @returns False if the driver does not support power state management, in which case nothing was
     * requested and the caller must use another mechanism.
     * @throws error::RuntimeError if the driver rejects the request.
     */
    virtual bool request_max_aiclk(bool max_aiclk) = 0;
};

}  // namespace tt::umd
