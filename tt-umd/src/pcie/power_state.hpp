// SPDX-FileCopyrightText: © 2026 Tenstorrent USA, Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <fcntl.h>

#include <cstdint>

#include "tt-kmd-lib/tt_kmd_lib.h"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/utils/kmd_versions.hpp"
#include "tt-umd/utils/semver.hpp"

namespace tt::umd {

// O_APPEND opts out of legacy mode in KMD >= 2.6.0, allowing the device to enter low-power idle states. A power
// aware fd contributes nothing to the device's power state until set_power_state() is called on it. Only Blackhole
// is opted in, since set_power_state() is a no-op on other architectures and they would never leave low power.
inline int power_aware_open_flags(tt::ARCH arch, const SemVer &kmd_version) {
    return (arch == tt::ARCH::BLACKHOLE && kmd_version >= KMD_POWER_STATE) ? O_APPEND : 0;
}

// Number of low-order bits of the power flags that are TT_POWER_FLAG_* values, as the KMD expects them.
inline constexpr uint8_t KMD_POWER_FLAG_BITS = 4;

inline constexpr uint16_t BUSY_POWER_FLAGS =
    TT_POWER_FLAG_MRISC_PHY_WAKEUP | TT_POWER_FLAG_L2CPU_ENABLE | TT_POWER_FLAG_TENSIX_ENABLE;

}  // namespace tt::umd
