// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>

namespace tt::umd {

// Which kind of simulator backs a simulated device. The values are also the simulation server's wire values
// (wire::SimulationBackendType), so they never change.
enum class SimulationBackendType : int8_t {
    TTSIM = 0,
    RTL = 1,
};

}  // namespace tt::umd
