// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device/reset/rtl_sim_risc_reset.hpp"

#include <fmt/format.h>

#include <array>
#include <cstdint>
#include <tt-logger/tt-logger.hpp>

#include "tt-umd/simulation/rtl_sim_communicator.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

namespace {

// Array of DM RiscType values for iteration.
constexpr std::array<RiscType, 8> RISC_TYPES_DMS = {
    RiscType::DM0,
    RiscType::DM1,
    RiscType::DM2,
    RiscType::DM3,
    RiscType::DM4,
    RiscType::DM5,
    RiscType::DM6,
    RiscType::DM7};

struct QuasarResetPlan {
    bool all_triscs = false;
    RiscType dms = RiscType::NONE;
    bool all_uncore = false;
    bool core_uncore = false;
};

// Decomposes a Quasar reset mask before issuing any simulator command:
// - Partial NEO TRISC masks are refused because the simulator only exposes a tile-wide all-TRISCs
//   reset command; accepting a subset would silently reset unselected TRISCs.
// - Assert runs TRISCs -> DM cores -> uncore and deassert runs the reverse so cores are held before
//   their uncore is reset and released only after the uncore and DM infrastructure are out of reset.
// - ALL_NEO_DMS_UNCORE makes NEO_DM_UNCORE redundant because it resets uncore across every tile.
QuasarResetPlan plan_quasar_reset(RiscType selected_riscs) {
    const bool all = (selected_riscs & RiscType::ALL) != RiscType::NONE;
    const RiscType trisc_bits = selected_riscs & RiscType::ALL_NEO_TRISCS;
    const bool all_triscs =
        all || (selected_riscs & RiscType::ALL_TRISCS) != RiscType::NONE || trisc_bits == RiscType::ALL_NEO_TRISCS;
    UMD_ASSERT(
        all_triscs || trisc_bits == RiscType::NONE,
        error::RuntimeError,
        fmt::format(
            "RtlSimRiscReset does not support resetting individual Quasar TRISC cores; select all NEO TRISCs or none. "
            "Got {}.",
            selected_riscs));

    const RiscType dm_bits = selected_riscs & RiscType::ALL_NEO_DMS;
    const RiscType dms =
        (all || (selected_riscs & RiscType::ALL_DATA_MOVEMENT) != RiscType::NONE) ? RiscType::ALL_NEO_DMS : dm_bits;

    const bool all_uncore = all || (selected_riscs & RiscType::ALL_NEO_DMS_UNCORE) != RiscType::NONE;
    const bool core_uncore = !all_uncore && (selected_riscs & RiscType::NEO_DM_UNCORE) != RiscType::NONE;
    return {all_triscs, dms, all_uncore, core_uncore};
}

}  // namespace

RtlSimRiscReset::RtlSimRiscReset(RtlSimCommunicator* communicator, tt::ARCH arch, std::recursive_mutex& device_lock) :
    communicator_(communicator), arch_(arch), device_lock_(device_lock) {}

void RtlSimRiscReset::assert_risc_reset(tt_xy_pair core, RiscType selected_riscs, [[maybe_unused]] NocId noc_id) {
    UMD_ASSERT(
        communicator_ != nullptr, error::RuntimeError, "RISC reset is not available for a client-mode RTL device.");
    std::lock_guard<std::recursive_mutex> lock(device_lock_);
    const auto x = static_cast<uint32_t>(core.x);
    const auto y = static_cast<uint32_t>(core.y);
    log_debug(tt::LogEmulationDriver, "Sending 'assert_risc_reset' signal for risc_type {}.", selected_riscs);
    if (arch_ == tt::ARCH::QUASAR) {
        const QuasarResetPlan plan = plan_quasar_reset(selected_riscs);
        if (plan.all_triscs) {
            communicator_->all_tensix_reset_assert(x, y);
        }
        if (plan.dms == RiscType::ALL_NEO_DMS) {
            communicator_->all_neo_dms_reset_assert(x, y);
        } else {
            for (uint32_t i = 0; i < RISC_TYPES_DMS.size(); ++i) {
                if ((plan.dms & RISC_TYPES_DMS[i]) != RiscType::NONE) {
                    communicator_->neo_dm_reset_assert(x, y, i);
                }
            }
        }
        if (plan.all_uncore) {
            communicator_->all_neo_dms_uncore_reset_assert();
        } else if (plan.core_uncore) {
            communicator_->neo_dm_uncore_reset_assert(x, y);
        }
        return;
    }

    // In case of Wormhole and Blackhole, we don't check which cores are selected, we just assert all tensix cores.
    communicator_->all_tensix_reset_assert(x, y);
}

void RtlSimRiscReset::deassert_risc_reset(
    tt_xy_pair core, RiscType selected_riscs, [[maybe_unused]] bool staggered_start, [[maybe_unused]] NocId noc_id) {
    UMD_ASSERT(
        communicator_ != nullptr, error::RuntimeError, "RISC reset is not available for a client-mode RTL device.");
    std::lock_guard<std::recursive_mutex> lock(device_lock_);
    const auto x = static_cast<uint32_t>(core.x);
    const auto y = static_cast<uint32_t>(core.y);
    log_debug(tt::LogEmulationDriver, "Sending 'deassert_risc_reset' signal for risc_type {}", selected_riscs);
    if (arch_ == tt::ARCH::QUASAR) {
        const QuasarResetPlan plan = plan_quasar_reset(selected_riscs);
        if (plan.all_uncore) {
            communicator_->all_neo_dms_uncore_reset_deassert();
        } else if (plan.core_uncore) {
            communicator_->neo_dm_uncore_reset_deassert(x, y);
        }
        if (plan.dms == RiscType::ALL_NEO_DMS) {
            communicator_->all_neo_dms_reset_deassert(x, y);
        } else {
            for (uint32_t i = 0; i < RISC_TYPES_DMS.size(); ++i) {
                if ((plan.dms & RISC_TYPES_DMS[i]) != RiscType::NONE) {
                    communicator_->neo_dm_reset_deassert(x, y, i);
                }
            }
        }
        if (plan.all_triscs) {
            communicator_->all_tensix_reset_deassert(x, y);
        }
        return;
    }

    communicator_->all_tensix_reset_deassert(x, y);
}

std::optional<RiscType> RtlSimRiscReset::get_risc_reset_state(
    [[maybe_unused]] tt_xy_pair core, [[maybe_unused]] NocId noc_id) {
    return std::nullopt;
}

}  // namespace tt::umd
