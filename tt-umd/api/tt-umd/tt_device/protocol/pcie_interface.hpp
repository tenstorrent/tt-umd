/*
 * SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstdint>
#include <optional>

#include "tt-umd/pcie/pcie_device_info.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/power_state.hpp"

namespace tt::umd {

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
     * @deprecated Use set_power_state(uint16_t flags, uint16_t valid_flags). Removed in 2.0.0.
     * @param state The requested power state.
     */
    [[deprecated("Use set_power_state(uint16_t flags, uint16_t valid_flags)")]] virtual void set_power_state(
        PowerState state) = 0;

    /**
     * @brief Returns whether the kernel driver accepts power state requests for this device.
     *
     * When false, set_power_state() does nothing and the caller must use another mechanism.
     */
    virtual bool supports_power_state_requests() const = 0;

    /**
     * @brief Requests power state flags from the kernel driver.
     *
     * The flag values are defined by the caller, this interface does not interpret them. Only the flags set in
     * @p valid_flags are updated; the others keep their previously requested value, so independent callers
     * (for example clock and power domains) do not undo each other, whichever order they call in. A no-op if
     * supports_power_state_requests() is false.
     *
     * @param flags Requested values of the flags selected by @p valid_flags.
     * @param valid_flags Mask of the flags this request updates.
     * @throws error::RuntimeError if the driver rejects the request.
     */
    virtual void set_power_state(uint16_t flags, uint16_t valid_flags) = 0;
};

}  // namespace tt::umd
