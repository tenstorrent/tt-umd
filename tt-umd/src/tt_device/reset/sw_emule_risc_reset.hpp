// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <optional>

#include "tt-umd/tt_device/reset/risc_reset.hpp"

namespace tt::umd {

// tt-emule starts a core's RISCs when a program launches, not on a reset release, so a reset request has nothing to
// drive and the state is not modelled.
class SWEmuleRiscReset final : public RiscReset {
public:
    void assert_risc_reset(tt_xy_pair, RiscType, NocId) override {}

    void deassert_risc_reset(tt_xy_pair, RiscType, bool, NocId) override {}

    std::optional<RiscType> get_risc_reset_state(tt_xy_pair, NocId) override { return std::nullopt; }
};

}  // namespace tt::umd
