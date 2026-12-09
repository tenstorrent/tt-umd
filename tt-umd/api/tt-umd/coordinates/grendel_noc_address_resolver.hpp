// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
#include <cstdint>

#include "tt-umd/coordinates/noc_address_resolver.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/noc_id.hpp"

namespace tt::umd {

class SocDescriptor;

/**
 * The Quasar NOC ATT global address windows, plus the mesh geometry needed to index into them.
 *
 * Each window is a base plus a power-of-two stride, and the ATT recovers the index by pure bit
 * slicing: it compares addr[63:mask] against the window base, takes the endpoint id from
 * addr[mask-1:ep_idx], and passes addr[ep_idx-1:0] through as the core-local address. So a window's
 * addressing granule is exactly `1 << ep_idx`, which is why validate() requires power-of-two
 * strides -- a stride the ATT cannot express silently targets the wrong tile.
 *
 * Provenance of the values below, from the qsr.s1 golden map's mask table
 * (models/qsr.s1/att/grendel_address_map_template.yaml in the grendelemulation repo):
 *
 *   window        compare            ep_idx  ep_id_size  table_offset  granule
 *   TensixNEO L1  0x10000000000      24      6           128           16 MiB  = stride
 *   config        0x1800000000       28      6           256           256 MiB = stride
 *   DDR large     0x1000000000000    32      6           120           4 GiB   = stride / 2
 *
 * Note the DDR case: the granule is one *D2D lane*, and a DRAM chiplet spans two, so dram_stride is
 * 2 granules (8 GiB per DRAM chiplet) and the lane is selected by the high bit of the offset within it.
 * That is also why both of a DRAM chiplet's lane coordinates map to the same channel.
 *
 * Indices are row-major over the relevant grid, matching the firmware generator's window expansion
 * (py/grendel_fw_gen/address_map.py in the grendelemulation repo).
 *
 * Coordinates are NOC0, which for the Grendel models is the *package* NoC frame -- the same
 * 1-based frame as topology.yaml, the generated address map's noc_x/noc_y columns, and the soc
 * descriptor in tt-umd-simulators (emu/qsr-s1-t6x1_DM/qsr-s1-t6x1_DM_emu.yaml).
 *
 * The package frame is not a preference: it is the only frame that can express every core. The
 * south DRAM chiplet D2D ingress row sits at package y=0, which has no representation once the quasar
 * origin is subtracted. See docs/GLOBAL_ADDRESSING.md section 2 in the grendelemulation repo.
 * Window indices are still counted from the mesh/grid origin, so the origin is subtracted here
 * rather than by the caller.
 *
 * The defaults describe **qsr.s1 specifically**, and are hardcoded here deliberately rather than
 * read from the soc descriptor: they are the same species of Grendel constant as the TLB offsets and
 * core tables in grendel_implementation.hpp, and a mismatch against the firmware's ATT programming
 * is caught by the emulation tests (an address matching no mask entry goes nowhere; a bad index
 * mismatches on readback) rather than corrupting silently.
 *
 * Do not assume they generalise. The qsr.s1 map is a *modified* copy of the DV template -- its DDR
 * mask ep-select fields were widened for the two-lane D2D split -- whereas models/quasar points at
 * the unmodified upstream map. A second Grendel model therefore needs its own table, which is why
 * GrendelNocAddressResolver takes one rather than hardcoding it internally.
 */
struct GrendelAddressWindows {
    // TensixNEO L1, 16 MiB per NEO tile, indexed row-major over the NEO grid.
    uint64_t neo_l1_base = 0x10000000000ULL;
    uint64_t neo_l1_stride = 0x1000000ULL;

    // Per-tile config aperture, 256 MiB per tile, indexed row-major over the full Quasar mesh.
    uint64_t config_base = 0x1800000000ULL;
    uint64_t config_stride = 0x10000000ULL;

    // DRAM chiplet GDDR, large (8 GiB) window, indexed by DRAM channel.
    uint64_t dram_base = 0x1000000000000ULL;
    uint64_t dram_stride = 0x200000000ULL;

    // CCE SRAM behind a DRAM endpoint. qsr.s1 address_map.csv, space=CCE: 0x1280000000, 4 MiB per
    // CCE, local 0x40000000. The host passes dram_l1_noc_offset plus a byte offset inside one CCE;
    // the resolver adds the CCE index. On the package ATT that offset is the window base itself.
    // A zero size disables this window.
    uint64_t dram_l1_noc_offset = 0x1280000000ULL;
    uint64_t dram_l1_base = 0x1280000000ULL;
    uint64_t dram_l1_stride = 0x400000ULL;
    uint64_t dram_l1_size = 0x400000ULL;

    // DRAM chiplet config aperture, lane 0. qsr.s1 address_map.csv, Config space of the DRAM chiplet: 0x1300000000,
    // 128 MiB per DRAM chiplet, local 0. Lane 1 is the same local map at 0x1380000000.
    uint64_t dram_chiplet_config_base = 0x1300000000ULL;
    uint64_t dram_chiplet_config_stride = 0x8000000ULL;

    // Package-frame coordinate of the Quasar mesh origin (topology.yaml placement.quasar_origin).
    uint32_t quasar_origin_x = 1;
    uint32_t quasar_origin_y = 1;

    // Full Quasar mesh width, used as the row stride for the config window index.
    //
    // NOTE: this is the *mesh* width (10), not the soc descriptor's grid.x_size. That grid is a
    // bounding box over everything drawn in the package -- it is 12 wide because it also spans the
    // Peripheral I/O chiplet column at x=11 -- and using it here would skew every config index by two tiles.
    uint32_t mesh_x_size = 10;
    uint32_t mesh_y_size = 6;

    // NEO grid origin and extent, in package coordinates.
    uint32_t neo_x_start = 2;
    uint32_t neo_y_start = 2;
    uint32_t neo_x_count = 8;
    uint32_t neo_y_count = 4;

    /** Whether package (x, y) falls inside the NEO grid, and so has an L1 window. */
    bool is_in_neo_grid(uint32_t noc0_x, uint32_t noc0_y) const;

    /** Flat address of a NEO tile's L1 at a byte offset. Requires is_in_neo_grid(). */
    uint64_t tensix_l1_address(uint32_t noc0_x, uint32_t noc0_y, uint64_t offset) const;

    /** Flat address of any mesh tile's config aperture at a register offset. */
    uint64_t config_address(uint32_t noc0_x, uint32_t noc0_y, uint64_t offset) const;

    /** Whether package (x, y) is inside the Quasar mesh, and so has a config aperture. */
    bool is_in_mesh(uint32_t noc0_x, uint32_t noc0_y) const;

    /** Flat address within a DRAM channel's GDDR window. */
    uint64_t dram_address(uint32_t channel, uint64_t offset) const;

    /**
     * Flat address of one CCE's register-plane offset.
     *
     * dram_cce_local_offset is relative to that CCE (reset vector 0x02000000, PF_CTRL 0x02200000,
     * DMRISC remap 0x02202000). channel selects the DRAM chiplet and location the CCE on it. The address
     * lands in the DRAM chiplet config window: chiplet-local on a chiplet-local package, and the package
     * ATT window (0x1300000000) otherwise.
     */
    uint64_t dram_cce_control_address(uint32_t channel, uint32_t location, uint64_t dram_cce_local_offset) const;

    /** Whether an address on a DRAM coordinate selects its local RISC SRAM rather than GDDR. */
    bool is_dram_l1_address(uint64_t address) const;

    /** Flat address within the SRAM associated with a DRAM channel. */
    uint64_t dram_l1_address(uint32_t channel, uint64_t address) const;

    /** Throw if the table is internally inconsistent (non power-of-two stride, empty grid). */
    void validate() const;
};

// One DMRISC remap entry. Addresses are bytes; the register stores them >> 6.
struct DramCceDmriscRemapEntry {
    uint64_t region_start = 0;
    uint64_t region_end = 0;
    uint64_t local_base = 0;
};

/**
 * Remap entries for one DRAM chiplet SPA instance: config, both CCE SRAMs, then that DRAM chiplet's GDDR.
 * SPA bounds come from the package windows. Local bases are the chiplet AXI targets.
 */
inline std::array<DramCceDmriscRemapEntry, 3> dram_cce_dmrisc_remap_entries(
    const GrendelAddressWindows& windows, uint32_t instance) {
    const uint64_t config =
        windows.dram_chiplet_config_base + static_cast<uint64_t>(instance) * windows.dram_chiplet_config_stride;
    // Both CCEs on the DRAM chiplet share one remap window. Each CCE SRAM slot is dram_l1_stride.
    const uint64_t sram_span = 2 * windows.dram_l1_stride;
    const uint64_t sram = windows.dram_l1_base + static_cast<uint64_t>(instance) * sram_span;
    const uint64_t gddr = windows.dram_base + static_cast<uint64_t>(instance) * windows.dram_stride;
    return {{
        {config, config + windows.dram_chiplet_config_stride, 0},
        {sram, sram + sram_span, 0x40000000ULL},
        {gddr, gddr + windows.dram_stride, 0x800000000ULL},
    }};
}

/**
 * Local-address windows used when a one- or two-DRAM-chiplet package is reached directly through
 * chippy (emu_axi or JTAG2AXI), rather than through a Quasar ATT.
 */
GrendelAddressWindows chiplet_local_address_windows(const SocDescriptor& soc_descriptor);

/**
 * Windows selected by the descriptor's address_space. chiplet_local keeps the 0x2000000000 CCE SRAM
 * tag. full_package, and a descriptor that omits the key, use the qsr.s1 table.
 */
GrendelAddressWindows address_windows_for(const SocDescriptor& soc_descriptor);

/**
 * Grendel/Quasar NocAddressResolver: selects an ATT global window from the core's CoreType and
 * flattens its coordinate into that window's index.
 *
 * DRAM channels come from the SocDescriptor rather than being derived from coordinates, so the
 * descriptor's own DRAM channel map stays the single source of truth for which GDDR window a core
 * belongs to.
 */
class GrendelNocAddressResolver : public NocAddressResolver {
public:
    /**
     * @param soc_descriptor Descriptor used for coordinate translation and DRAM channel lookup.
     *                       Must outlive this resolver.
     * @param windows Address window table. Validated at construction.
     */
    explicit GrendelNocAddressResolver(const SocDescriptor& soc_descriptor, const GrendelAddressWindows& windows = {});

    uint64_t to_flat_address(const CoreCoord& core, uint64_t offset, NocId noc_id) const override;

    /**
     * Flat address of a CCE register offset on the DRAM core that selects that CCE.
     * The core is the same TRANSLATED DRAM coordinate the CCE control plane already accepts.
     */
    uint64_t dram_cce_control_address(const CoreCoord& core, uint64_t dram_cce_local_offset) const;

    /**
     * Chiplet-local SRAM of one Peripheral I/O chiplet ethernet core. offset is a byte offset inside that core's
     * eth_l1_size region. The core is the ethernet coordinate from the descriptor.
     */
    uint64_t eth_cce_sram_address(const CoreCoord& core, uint64_t offset) const;

    /**
     * Chiplet-local register offset on one Peripheral I/O chiplet ethernet core. register_offset is relative to
     * the tt_cluster_ctrl (reset vector 0, PF_CTRL reset 0x200000) of the CCE that core is.
     */
    uint64_t eth_cce_control_address(const CoreCoord& core, uint64_t register_offset) const;

    const GrendelAddressWindows& get_windows() const { return windows_; }

private:
    const SocDescriptor* soc_descriptor_;
    GrendelAddressWindows windows_;
};

}  // namespace tt::umd
