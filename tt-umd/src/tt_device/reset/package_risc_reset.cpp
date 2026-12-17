// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device/reset/package_risc_reset.hpp"

#include <fmt/format.h>

#include <utility>

#include "tt-umd/package_layout.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

PackageRiscReset::PackageRiscReset(
    const SocArchDescriptor* descriptor, std::unique_ptr<RiscReset> cce_reset, RiscReset* tile_reset) :
    descriptor_(descriptor), cce_reset_(std::move(cce_reset)), tile_reset_(tile_reset) {
    UMD_ASSERT(descriptor_ != nullptr, error::RuntimeError, "PackageRiscReset requires a SoC descriptor.");
    UMD_ASSERT(cce_reset_ != nullptr, error::RuntimeError, "PackageRiscReset requires a CCE reset.");
}

void PackageRiscReset::assert_risc_reset(tt_xy_pair core, RiscType selected_riscs, NocId noc_id) {
    reset_for(core).assert_risc_reset(core, selected_riscs, noc_id);
}

void PackageRiscReset::deassert_risc_reset(
    tt_xy_pair core, RiscType selected_riscs, bool staggered_start, NocId noc_id) {
    reset_for(core).deassert_risc_reset(core, selected_riscs, staggered_start, noc_id);
}

std::optional<RiscType> PackageRiscReset::get_risc_reset_state(tt_xy_pair core, NocId noc_id) {
    return reset_for(core).get_risc_reset_state(core, noc_id);
}

RiscReset& PackageRiscReset::reset_for(tt_xy_pair core) const {
    const PackageLayout& layout = descriptor_->get_package_layout();
    if (layout.dram_chiplet_cce_at(core).has_value() || layout.ethernet_chiplet_cce_at(core) != nullptr) {
        return *cce_reset_;
    }
    UMD_ASSERT(
        tile_reset_ != nullptr,
        error::RuntimeError,
        fmt::format("Core {} is not a CCE, and this package has no reset for other cores.", core.str()));
    return *tile_reset_;
}

}  // namespace tt::umd
