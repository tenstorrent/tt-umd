// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

/**
 * The coordinate to send the RTL simulator for an access to @p core over @p noc.
 *
 * The simulator's host port injects every access on NOC0 and takes the coordinate it is given as a NOC0
 * coordinate; its protocol has no field for the NOC. An access resolved for NOC1 is therefore carried over
 * NOC0 to the same tile, rather than landing on whichever tile has @p core as its NOC0 coordinate.
 *
 * Requires NOC translation to be off in @p soc_descriptor, as on every RTL simulation device: @p core is then a
 * raw NOC1 coordinate. A translated one names a different tile in the NOC1 table, so mapping it throws.
 */
inline tt_xy_pair rtl_sim_wire_core(const SocDescriptor* soc_descriptor, tt_xy_pair core, NocId noc) {
    if (noc != NocId::NOC1) {
        return core;
    }
    UMD_ASSERT(
        soc_descriptor != nullptr, error::RuntimeError, "Mapping a NOC1 coordinate to NOC0 needs a SoC descriptor.");
    UMD_ASSERT(
        !soc_descriptor->get_noc_translation_enabled(),
        error::RuntimeError,
        "Mapping a NOC1 coordinate to NOC0 needs NOC translation to be off.");
    return soc_descriptor->translate_coord_to(core, CoordSystem::NOC1, CoordSystem::NOC0);
}

}  // namespace tt::umd
