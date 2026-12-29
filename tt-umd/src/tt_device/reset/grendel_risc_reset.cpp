// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device/reset/grendel_risc_reset.hpp"

#include <fmt/format.h>

#include <tt-logger/tt-logger.hpp>

#include "arch/tensix_soft_reset_layout.hpp"
#include "tt-umd/arch/grendel_implementation.hpp"
#include "tt-umd/coordinates/att/att_resolver.hpp"
#include "tt-umd/driver_atomics.hpp"
#include "tt-umd/tt_device/protocol/device_protocol.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/register_access_width.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

namespace {

constexpr uint32_t NUM_TRISCS_PER_NEO = 4;

template <typename Register>
constexpr RegisterAccessWidth ACCESS_WIDTH =
    sizeof(Register) == sizeof(uint64_t) ? RegisterAccessWidth::BITS64 : RegisterAccessWidth::BITS32;

RiscType trisc_flag(uint32_t neo, uint32_t trisc) {
    return static_cast<RiscType>(static_cast<uint64_t>(RiscType::NEO0_TRISC0) << (neo * NUM_TRISCS_PER_NEO + trisc));
}

uint32_t trisc_bit(uint32_t trisc) { return grendel::SOFT_RESET_TRISC0 << trisc; }

bool selects_any(RiscType selected, RiscType riscs) { return (selected & riscs) != RiscType::NONE; }

uint64_t neo_soft_reset_addr(uint32_t neo) {
    return grendel::NEO_SOFT_RESET_0_ADDR + uint64_t{neo} * grendel::NEO_REGISTER_STRIDE;
}

// The SOFT_RESET_0 bits of the TRISCs of @p neo in @p riscs.
uint32_t trisc_bits(RiscType riscs, uint32_t neo) {
    const bool all = selects_any(riscs, RiscType::ALL | RiscType::ALL_TRISCS);
    uint32_t bits = 0;
    for (uint32_t trisc = 0; trisc < NUM_TRISCS_PER_NEO; trisc++) {
        if (all || selects_any(riscs, trisc_flag(neo, trisc))) {
            bits |= trisc_bit(trisc);
        }
    }
    return bits;
}

const TensixSoftResetLayout& tile_reset_layout() { return get_tensix_soft_reset_layout(tt::ARCH::QUASAR); }

}  // namespace

GrendelRiscReset::GrendelRiscReset(
    DeviceProtocol* device_protocol,
    const att::EndpointResolver* resolver,
    DmUncoreReset dm_uncore_reset,
    std::recursive_mutex* device_lock) :
    device_protocol_(device_protocol),
    resolver_(resolver),
    dm_uncore_reset_(dm_uncore_reset),
    lock_(device_lock != nullptr ? *device_lock : own_lock_) {
    UMD_ASSERT(device_protocol_ != nullptr, error::RuntimeError, "GrendelRiscReset requires a DeviceProtocol.");
}

void GrendelRiscReset::assert_risc_reset(tt_xy_pair core, RiscType selected_riscs, NocId noc_id) {
    const TileResetBits tile_bits = select_tile_reset_bits(selected_riscs);
    std::lock_guard<std::recursive_mutex> lock(lock_);
    for (uint32_t neo = 0; neo < grendel::NUM_NEOS_PER_TENSIX; neo++) {
        update_register<uint32_t>(
            core, neo_soft_reset_addr(neo), trisc_bits(selected_riscs, neo), /*set_bits=*/true, noc_id);
    }
    update_register<uint64_t>(core, tile_reset_layout().address, tile_bits.dm_cores, /*set_bits=*/false, noc_id);
    update_register<uint64_t>(core, tile_reset_layout().address, tile_bits.dm_uncore, /*set_bits=*/false, noc_id);
}

void GrendelRiscReset::deassert_risc_reset(
    tt_xy_pair core, RiscType selected_riscs, [[maybe_unused]] bool staggered_start, NocId noc_id) {
    const TileResetBits tile_bits = select_tile_reset_bits(selected_riscs);
    std::lock_guard<std::recursive_mutex> lock(lock_);
    update_register<uint64_t>(core, tile_reset_layout().address, tile_bits.dm_uncore, /*set_bits=*/true, noc_id);
    update_register<uint64_t>(core, tile_reset_layout().address, tile_bits.dm_cores, /*set_bits=*/true, noc_id);
    for (uint32_t neo = 0; neo < grendel::NUM_NEOS_PER_TENSIX; neo++) {
        update_register<uint32_t>(
            core, neo_soft_reset_addr(neo), trisc_bits(selected_riscs, neo), /*set_bits=*/false, noc_id);
    }
}

std::optional<RiscType> GrendelRiscReset::get_risc_reset_state(tt_xy_pair core, NocId noc_id) {
    std::lock_guard<std::recursive_mutex> lock(lock_);
    // The layout decodes set bits, and a held DM core's bit is cleared.
    const uint64_t released = read_register<uint64_t>(core, tile_reset_layout().address, noc_id);
    RiscType held = tile_reset_layout().to_risc_type(static_cast<uint32_t>(~released));

    for (uint32_t neo = 0; neo < grendel::NUM_NEOS_PER_TENSIX; neo++) {
        const uint32_t soft_reset = read_register<uint32_t>(core, neo_soft_reset_addr(neo), noc_id);
        for (uint32_t trisc = 0; trisc < NUM_TRISCS_PER_NEO; trisc++) {
            if ((soft_reset & trisc_bit(trisc)) != 0) {
                held |= trisc_flag(neo, trisc) | RiscType::ALL_TRISCS | RiscType::ALL;
            }
        }
    }
    return held;
}

GrendelRiscReset::TileResetBits GrendelRiscReset::select_tile_reset_bits(RiscType selected_riscs) const {
    const uint32_t bits = tile_reset_layout().to_register_bits(selected_riscs);
    TileResetBits selected{bits & ~grendel::SOFT_RESET_DM_UNCORE, bits & grendel::SOFT_RESET_DM_UNCORE};
    if (selected.dm_uncore != 0 && dm_uncore_reset_ == DmUncoreReset::LEFT_ALONE) {
        log_debug(LogUMD, "Skipping the DM uncore in the reset of {}: this device cannot reset it.", selected_riscs);
        selected.dm_uncore = 0;
    }
    return selected;
}

template <typename Register>
void GrendelRiscReset::update_register(tt_xy_pair core, uint64_t addr, Register bits, bool set_bits, NocId noc_id) {
    if (bits == 0) {
        return;
    }
    const Register current = read_register<Register>(core, addr, noc_id);
    const Register updated = set_bits ? (current | bits) : (current & ~bits);
    const auto [target_core, target_addr] = resolve_target(core, addr, sizeof(updated), noc_id);
    device_protocol_->write_ctrl(&updated, target_core, target_addr, sizeof(updated), noc_id, ACCESS_WIDTH<Register>);
    tt_driver_atomics::sfence();
}

template <typename Register>
Register GrendelRiscReset::read_register(tt_xy_pair core, uint64_t addr, NocId noc_id) {
    const auto [target_core, target_addr] = resolve_target(core, addr, sizeof(Register), noc_id);
    Register value = 0;
    device_protocol_->read_ctrl(&value, target_core, target_addr, sizeof(value), noc_id, ACCESS_WIDTH<Register>);
    return value;
}

std::pair<tt_xy_pair, uint64_t> GrendelRiscReset::resolve_target(
    tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id) const {
    if (resolver_ == nullptr) {
        return {core, addr};
    }
    UMD_ASSERT(
        noc_id != NocId::SYSTEM_NOC,
        error::RuntimeError,
        fmt::format("The RISC resets of core {} cannot be reached over the system NOC.", core.str()));
    // Every reset register lies above L1, where the resolver ignores the core type.
    return {tt_xy_pair(0, 0), resolver_->resolve(core, CoreType::TENSIX, addr, size)};
}

}  // namespace tt::umd
