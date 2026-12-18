// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
#include <string>
#include <vector>

#include "tt-umd/utils/timeouts.hpp"

namespace tt::umd {

// Wraps WarmReset entry points with a follow-up TopologyDiscovery::discover() and retries
// the whole sequence if the reset or discovery fails. This works around transient states
// that only another reset can clear (e.g. a device that doesn't come back from reset, or an
// ETH core that never recovers its heartbeat).
//
// Each method returns true if a (reset, discovery) attempt eventually succeeds, false
// otherwise.
//
// warm_reset_chip_id() and warm_reset_pci_bdfs() select devices as the WarmReset methods of the same
// name do: a non-empty list that names no device resets nothing, so every attempt fails and the
// method returns false.
class WarmResetWithRecovery {
public:
    static bool warm_reset(
        int max_attempts = 3,
        bool reset_m3 = false,
        bool secondary_bus_reset = true,
        std::chrono::milliseconds m3_delay = timeout::WARM_RESET_M3_TIMEOUT);

    static bool warm_reset_chip_id(
        const std::vector<int>& chip_ids = {},
        int max_attempts = 3,
        bool reset_m3 = false,
        bool secondary_bus_reset = true,
        std::chrono::milliseconds m3_delay = timeout::WARM_RESET_M3_TIMEOUT);

    static bool warm_reset_pci_bdfs(
        const std::vector<std::string>& pci_bdfs = {},
        int max_attempts = 3,
        bool reset_m3 = false,
        bool secondary_bus_reset = true,
        std::chrono::milliseconds m3_delay = timeout::WARM_RESET_M3_TIMEOUT);

    static bool ubb_warm_reset(
        int max_attempts = 3, std::chrono::milliseconds timeout_ms = timeout::UBB_WARM_RESET_TIMEOUT);
};

}  // namespace tt::umd
