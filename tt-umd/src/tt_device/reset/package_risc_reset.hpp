// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <memory>
#include <optional>

#include "tt-umd/tt_device/reset/risc_reset.hpp"

namespace tt::umd {

class SocArchDescriptor;

/**
 * @brief The RiscReset of a Grendel chiplet package device. Sends each call on a CCE (a DRAM chiplet CCE or
 * an ethernet chiplet CCE, per the descriptor's package layout) to the CCE reset and every other core to the
 * tile reset, so a package with other core kinds adds a tile reset without touching CCE reset.
 *
 * The descriptor and the tile reset are non-owning and must outlive this object.
 *
 * @throws error::RuntimeError naming the core, from each call on a core that is not a CCE when there
 *         is no tile reset.
 */
class PackageRiscReset : public RiscReset {
public:
    /**
     * @param descriptor Supplies the package layout.
     * @param cce_reset Resets the package's CCEs (CceRiscReset).
     * @param tile_reset Resets the other cores; null when the package has none, as in the DRAM-chiplet-only
     *                   and mmk packages.
     * @throws error::RuntimeError if @p descriptor or @p cce_reset is null.
     */
    PackageRiscReset(const SocArchDescriptor* descriptor, std::unique_ptr<RiscReset> cce_reset, RiscReset* tile_reset);

    void assert_risc_reset(tt_xy_pair core, RiscType selected_riscs, NocId noc_id = NocId::DEFAULT_NOC) override;

    void deassert_risc_reset(
        tt_xy_pair core, RiscType selected_riscs, bool staggered_start, NocId noc_id = NocId::DEFAULT_NOC) override;

    std::optional<RiscType> get_risc_reset_state(tt_xy_pair core, NocId noc_id = NocId::DEFAULT_NOC) override;

private:
    RiscReset& reset_for(tt_xy_pair core) const;

    const SocArchDescriptor* descriptor_ = nullptr;
    std::unique_ptr<RiscReset> cce_reset_;
    RiscReset* tile_reset_ = nullptr;
};

}  // namespace tt::umd
