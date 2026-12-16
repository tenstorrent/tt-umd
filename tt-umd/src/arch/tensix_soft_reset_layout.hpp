// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>

#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/risc_type.hpp"

namespace tt::umd {

/**
 * @brief Where an architecture's per-tile Tensix soft-reset register lives and how its bits map onto RISCs.
 *
 * Read from the concrete architecture implementations, which keep the soft-reset getters the
 * ArchitectureImplementation interface deprecates, so RiscReset and the cluster-wide reset broadcast
 * do not depend on the deprecated interface.
 */
struct TensixSoftResetLayout {
    uint64_t address;
    // Set on deassert to start the RISCs one after another rather than together.
    uint32_t staggered_start_bits;
    uint32_t (*to_register_bits)(RiscType riscs);
    RiscType (*to_risc_type)(uint32_t register_bits);
};

/**
 * @brief Returns the soft-reset layout of an architecture.
 * @throws error::RuntimeError if UMD has no implementation for the architecture.
 */
const TensixSoftResetLayout& get_tensix_soft_reset_layout(tt::ARCH arch);

}  // namespace tt::umd
