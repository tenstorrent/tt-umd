// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <utility>

#include "tt-umd/tt_device/reset/risc_reset.hpp"

namespace tt::umd {
class DeviceProtocol;

namespace att {
class EndpointResolver;
}

/** Whether a GrendelRiscReset may change the reset of a tile's DM uncore. */
enum class DmUncoreReset {
    // The uncore flags, and RiscType::ALL, drive the uncore's bit.
    DRIVEN,
    // The uncore's bit is always written back as read, for a device that cannot reset its uncore.
    LEFT_ALONE,
};

/**
 * @brief RiscReset for Quasar tiles, whose RISCs are held by two kinds of tile register:
 *
 * | RISCs            | Register                                        | Width  | Bit    | Held when |
 * |------------------|-------------------------------------------------|--------|--------|-----------|
 * | DM core i (0-7)  | SMN_SLV_TILE_RESET, 0x030179B0                  | 64-bit | 8 + i  | 0         |
 * | DM uncore        | SMN_SLV_TILE_RESET, 0x030179B0                  | 64-bit | 16     | 0         |
 * | TRISC i of Neo n | SOFT_RESET_0 of Neo n, 0x018000B8 + 0x10000 * n | 32-bit | 11 + i | 1         |
 *
 * Selection:
 * - ALL is every DM core, the DM uncore and all 16 TRISCs. ALL_DATA_MOVEMENT is the eight DM cores, without the
 *   uncore. ALL_TRISCS is all 16 TRISCs.
 * - ALL_NEO_DMS_UNCORE and NEO_DM_UNCORE both mean the uncore of the addressed tile.
 * - The Tensix and Ethernet flags of other architectures (BRISC, TRISC0-2, NCRISC, ERISC0-1), alone or combined with
 *   others, throw error::RuntimeError before any device access.
 *
 * Accesses:
 * - Each register is changed by a read followed by a write, through the protocol's read_ctrl / write_ctrl, as one
 *   access of the width above. Bits of RISCs that are not selected, and bits that hold no RISC, are written back as
 *   read. Registers holding no selected RISC are neither read nor written.
 * - The selected TRISCs of one Neo change in a single write, because holding only one side of a mailbox can hang the
 *   other.
 * - The uncore must be released whenever its cores are, so the cores and the uncore never change in the same write: a
 *   selection with both reads and writes SMN_SLV_TILE_RESET twice.
 *
 * Calls on one object are safe from several threads and run one at a time, so a state read never sees another call half
 * done. With a device lock, a call is also serialized with every access that takes that lock. Nothing serializes it
 * with other writers of these registers, such as another process's resets or firmware on the tile.
 *
 * ALL, the TRISC flags and get_risc_reset_state() need a Tensix tile. A dispatch tile has DM cores and an uncore but
 * no Neo registers, so select only DM and uncore flags there.
 */
class GrendelRiscReset : public RiscReset {
public:
    /**
     * @param device_protocol Reaches the tile registers. Non-owning, must outlive this object.
     * @param resolver Folds a coordinate and a register address into the flat address the protocol takes, for a
     *        protocol that carries no coordinate: accesses then go to core (0, 0) at the folded address. Non-owning,
     *        must outlive this object. Null hands the protocol the caller's coordinate and the tile-local address.
     * @param dm_uncore_reset Whether the uncore's reset may be changed.
     * @param device_lock The lock that serializes the device's other accesses, held for the whole of each call.
     *        Non-owning, must outlive this object. Null uses a lock of this object's own.
     * @throws error::RuntimeError if @p device_protocol is null.
     */
    GrendelRiscReset(
        DeviceProtocol* device_protocol,
        const att::EndpointResolver* resolver,
        DmUncoreReset dm_uncore_reset,
        std::recursive_mutex* device_lock);

    /**
     * Holds the selected RISCs: first the TRISCs, from Neo 0 to Neo 3, then the DM cores, then the uncore.
     *
     * A selected DM core may have an access in flight only if the uncore is selected with it and is
     * DmUncoreReset::DRIVEN: resetting the uncore too clears the response the core would otherwise leave behind.
     *
     * With DmUncoreReset::LEFT_ALONE the uncore is skipped, so selecting nothing else accesses no register.
     *
     * @throws error::RuntimeError before any device access if @p selected_riscs has a flag of another architecture, or
     *         if there is a resolver and it has no endpoint for @p core or @p noc_id is NocId::SYSTEM_NOC, which does
     *         not carry folded addresses.
     */
    void assert_risc_reset(tt_xy_pair core, RiscType selected_riscs, NocId noc_id = NocId::DEFAULT_NOC) override;

    /**
     * Releases the selected RISCs in the opposite order: the uncore, then the DM cores, then the TRISCs, from Neo 0 to
     * Neo 3. Skips the uncore and throws as assert_risc_reset() does.
     *
     * A released RISC runs at once, so its code and start address must be in place: for a DM core its reset vector,
     * for TRISC i of a Neo that Neo's TRISC<i>_RESET_PC, with bit i of its TRISC_RESET_PC_OVERRIDE set. A DM core
     * also needs its uncore released, which selecting only the core does not do.
     *
     * @param staggered_start Has no effect: Quasar has no staggered start.
     */
    void deassert_risc_reset(
        tt_xy_pair core, RiscType selected_riscs, bool staggered_start, NocId noc_id = NocId::DEFAULT_NOC) override;

    /**
     * Reads which RISCs are held, from SMN_SLV_TILE_RESET and all four SOFT_RESET_0 registers.
     *
     * @return The flag of each held DM core and TRISC, and NEO_DM_UNCORE if the uncore is held, whichever
     *         DmUncoreReset applies. ALL_DATA_MOVEMENT, ALL_TRISCS and ALL are added when at least one DM core, one
     *         TRISC, or one of either is held; they don't mean that every one is. Always has a value.
     * @throws error::RuntimeError before any device access if there is a resolver and it has no endpoint for @p core or
     *         @p noc_id is NocId::SYSTEM_NOC.
     */
    std::optional<RiscType> get_risc_reset_state(tt_xy_pair core, NocId noc_id = NocId::DEFAULT_NOC) override;

private:
    // Bits of SMN_SLV_TILE_RESET, split because the DM cores and the uncore change in separate writes.
    struct TileResetBits {
        uint64_t dm_cores;
        uint64_t dm_uncore;
    };

    // Throws if @p selected_riscs has a flag of another architecture, so call it before the first device access.
    TileResetBits select_tile_reset_bits(RiscType selected_riscs) const;

    // Sets or clears @p bits and writes the rest back as read. No access when @p bits is 0.
    template <typename Register>
    void update_register(tt_xy_pair core, uint64_t addr, Register bits, bool set_bits, NocId noc_id);

    template <typename Register>
    Register read_register(tt_xy_pair core, uint64_t addr, NocId noc_id);

    // The coordinate and address the protocol takes for @p addr of @p core.
    std::pair<tt_xy_pair, uint64_t> resolve_target(tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id) const;

    DeviceProtocol* device_protocol_ = nullptr;
    const att::EndpointResolver* resolver_ = nullptr;
    DmUncoreReset dm_uncore_reset_;
    std::recursive_mutex own_lock_;
    // The device lock, or own_lock_ without one. Held for a whole call, so concurrent resets of different RISCs on one
    // tile keep each other's bits. Recursive because the protocol may take the device lock again for each access.
    std::recursive_mutex& lock_;
};

}  // namespace tt::umd
