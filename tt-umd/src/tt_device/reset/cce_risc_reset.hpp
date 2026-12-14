// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <mutex>
#include <optional>

#include "tt-umd/tt_device/reset/risc_reset.hpp"

namespace tt::umd {

class DeviceProtocol;
class SocArchDescriptor;

namespace att {
class EndpointResolver;
}  // namespace att

/**
 * @brief RiscReset for the CCEs of a Grendel chiplet package: DRAM chiplet CCEs (DRAM cores) and ethernet chiplet
 * CCEs (eth cores), as the descriptor's package layout names them.
 *
 * Each call read-modifies-writes the CCE's PF_CTRL_RESET (1 = released), as 8-byte control accesses
 * at the origin coordinate, at the flat address the resolver gives for the core's control range plus
 * the register offset, and writes no other register. Harts map from DM0..DM7 (BRISC and NCRISC as DM0
 * and DM1); ALL, ALL_DATA_MOVEMENT and the whole of ALL_NEO_DMS select all eight. Selections that map
 * to no bit do nothing.
 *
 * The uncore is reset only on a DRAM chiplet CCE, by NEO_DM_UNCORE, ALL_NEO_DMS_UNCORE or ALL: an assert
 * holds the harts first, then the uncore; a deassert releases the uncore, then the harts. An uncore
 * release restores no other register: the DMRISC remap entries hold device-to-device addresses, and
 * bring-up writes them. An ethernet chiplet CCE's uncore is never touched: holding it stalls its AXI master,
 * and bring-up owns it. No reset vector is written; staggered_start is ignored.
 *
 * Every pointer is non-owning and must outlive this object.
 *
 * @throws error::RuntimeError from each call when the core is not a CCE in the layout.
 */
class CceRiscReset : public RiscReset {
public:
    /**
     * @param protocol Carries the control accesses.
     * @param resolver The table the host resolves through; must declare the DRAM_CCE_CTRL and
     *                 ETH_CCE_CTRL local ranges for the cores reset through it.
     * @param descriptor Supplies the package layout.
     * @throws error::RuntimeError if any pointer is null.
     */
    CceRiscReset(DeviceProtocol* protocol, const att::EndpointResolver* resolver, const SocArchDescriptor* descriptor);

    void assert_risc_reset(tt_xy_pair core, RiscType selected_riscs, NocId noc_id = NocId::DEFAULT_NOC) override;

    void deassert_risc_reset(
        tt_xy_pair core, RiscType selected_riscs, bool staggered_start, NocId noc_id = NocId::DEFAULT_NOC) override;

    std::optional<RiscType> get_risc_reset_state(tt_xy_pair core, NocId noc_id = NocId::DEFAULT_NOC) override;

private:
    struct Cce {
        tt_xy_pair core;
        bool dram_chiplet;  // DRAM chiplet CCE (DRAM core), else ethernet chiplet CCE (eth core)
    };

    Cce find_cce(tt_xy_pair core) const;
    uint64_t control_address(const Cce& cce, uint64_t offset) const;
    uint64_t read_control(const Cce& cce, uint64_t offset, NocId noc_id);
    void write_control(const Cce& cce, uint64_t offset, uint64_t value, NocId noc_id);
    void update_pf_ctrl_reset(const Cce& cce, uint64_t bits, bool release, NocId noc_id);

    DeviceProtocol* protocol_ = nullptr;
    const att::EndpointResolver* resolver_ = nullptr;
    const SocArchDescriptor* descriptor_ = nullptr;
    // Held for a whole call, so a concurrent reset of another hart on the same CCE keeps each other's
    // bits and the uncore and hart steps of one call stay in order.
    std::mutex reset_mutex_;
};

}  // namespace tt::umd
