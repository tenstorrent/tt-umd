// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <optional>

namespace tt::umd {

/**
 * @brief Requested hardware power domain state for a device.
 */
enum class PowerState : uint8_t {
    HIGH,  ///< Claims all power domains.
    LOW,   ///< Releases power domains, allowing the device to enter lower power states.
};

/**
 * @brief A vote for individual hardware power domains of a device.
 *
 * A field holding true asks for that domain to stay powered, false lets it power down, and an empty field
 * keeps the vote this device handle made for it before. Votes belong to the open device handle, and for each
 * domain the latest vote on that handle wins. The KMD ORs the votes of all open handles, so a domain stays
 * powered while any handle, in any process, asks for it. A component whose needs are independent of the rest
 * of the process should open its own handle and vote there, rather than share one and have its vote replaced.
 *
 * PowerState::HIGH is the same vote as all three fields true, and PowerState::LOW as all three false.
 */
struct PowerDomains {
    /// GDDR PHY awake. Powering it down keeps DRAM contents (the DRAM goes into self-refresh), but DRAM is not
    /// accessible until it is woken again.
    std::optional<bool> gddr_phy;
    /// Tensix clocks. Powering them down clock-gates the Tensix cores; a NOC access to a gated Tensix core
    /// hangs the chip.
    std::optional<bool> tensix;
    /// L2CPU clocks.
    std::optional<bool> l2cpu;
};

}  // namespace tt::umd
