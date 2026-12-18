// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "arch/tensix_soft_reset_layout.hpp"

#include "tt-umd/arch/blackhole_implementation.hpp"
#include "tt-umd/arch/grendel_implementation.hpp"
#include "tt-umd/arch/wormhole_implementation.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

namespace {

// Read from the concrete architecture implementations, which keep the soft-reset getters the
// ArchitectureImplementation interface deprecates, so RiscReset and the cluster-wide reset broadcast do not depend on
// the deprecated interface. Calls go through the concrete Implementation type, whose overrides are not deprecated.
template <typename Implementation>
TensixSoftResetLayout make_layout() {
    static const Implementation implementation;
    return {
        implementation.get_tensix_soft_reset_addr(),
        implementation.get_soft_reset_staggered_start(),
        [](RiscType riscs) { return implementation.get_soft_reset_reg_value(riscs); },
        [](uint32_t register_bits) { return implementation.get_soft_reset_risc_type(register_bits); }};
}

}  // namespace

const TensixSoftResetLayout& get_tensix_soft_reset_layout(tt::ARCH arch) {
    switch (arch) {
        case tt::ARCH::WORMHOLE_B0: {
            static const TensixSoftResetLayout layout = make_layout<WormholeImplementation>();
            return layout;
        }
        case tt::ARCH::BLACKHOLE: {
            static const TensixSoftResetLayout layout = make_layout<BlackholeImplementation>();
            return layout;
        }
        case tt::ARCH::QUASAR: {
            static const TensixSoftResetLayout layout = make_layout<GrendelImplementation>();
            return layout;
        }
        default:
            UMD_THROW(error::RuntimeError, "No Tensix soft-reset layout for this architecture.");
    }
}

}  // namespace tt::umd
