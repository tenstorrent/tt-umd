// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device/reset/tt_sim_risc_reset.hpp"

#include <tt-logger/tt-logger.hpp>

#include "tt-umd/arch/architecture_implementation.hpp"
#include "tt-umd/tt_device/protocol/device_protocol.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

TTSimRiscReset::TTSimRiscReset(
    DeviceProtocol* protocol,
    ArchitectureImplementation* architecture_impl,
    bool inverted_reset_polarity,
    std::recursive_mutex& device_lock) :
    protocol_(protocol),
    architecture_impl_(architecture_impl),
    inverted_reset_polarity_(inverted_reset_polarity),
    device_lock_(device_lock) {
    UMD_ASSERT(
        protocol_ != nullptr && architecture_impl_ != nullptr,
        error::RuntimeError,
        "TTSimRiscReset requires a DeviceProtocol and an ArchitectureImplementation.");
}

void TTSimRiscReset::update_reset_register(tt_xy_pair core, RiscType selected_riscs, bool set_bits, NocId noc_id) {
    std::lock_guard<std::recursive_mutex> lock(device_lock_);
    const uint64_t soft_reset_addr = architecture_impl_->get_tensix_soft_reset_addr();
    const uint32_t soft_reset_update = architecture_impl_->get_soft_reset_reg_value(selected_riscs);

    // Quasar holds its DM cores in reset with the bit cleared rather than set, and reads and writes
    // the register as 64 bits.
    if (inverted_reset_polarity_) {
        uint64_t reset_value = 0;
        protocol_->read_data(&reset_value, core, soft_reset_addr, sizeof(reset_value), noc_id);
        reset_value = set_bits ? (reset_value & ~static_cast<uint64_t>(soft_reset_update))
                               : (reset_value | static_cast<uint64_t>(soft_reset_update));
        protocol_->write_data(&reset_value, core, soft_reset_addr, sizeof(reset_value), noc_id);
        return;
    }

    uint32_t reset_value = 0;
    protocol_->read_data(&reset_value, core, soft_reset_addr, sizeof(reset_value), noc_id);
    reset_value = set_bits ? (reset_value | soft_reset_update) : (reset_value & ~soft_reset_update);
    protocol_->write_data(&reset_value, core, soft_reset_addr, sizeof(reset_value), noc_id);
}

void TTSimRiscReset::assert_risc_reset(tt_xy_pair core, RiscType selected_riscs, NocId noc_id) {
    log_debug(tt::LogEmulationDriver, "Sending 'assert_risc_reset' signal for risc_type {}", selected_riscs);
    update_reset_register(core, selected_riscs, /*set_bits=*/true, noc_id);
}

// A simulator starts its RISCs together, so staggered_start has nothing to drive.
void TTSimRiscReset::deassert_risc_reset(
    tt_xy_pair core, RiscType selected_riscs, [[maybe_unused]] bool staggered_start, NocId noc_id) {
    log_debug(tt::LogEmulationDriver, "Sending 'deassert_risc_reset' signal for risc_type {}", selected_riscs);
    update_reset_register(core, selected_riscs, /*set_bits=*/false, noc_id);
}

std::optional<RiscType> TTSimRiscReset::get_risc_reset_state(tt_xy_pair core, NocId noc_id) {
    std::lock_guard<std::recursive_mutex> lock(device_lock_);
    const uint64_t soft_reset_addr = architecture_impl_->get_tensix_soft_reset_addr();

    // With inverted polarity a cleared bit means held in reset, so flip the bits before decoding.
    if (inverted_reset_polarity_) {
        uint64_t reset_value = 0;
        protocol_->read_data(&reset_value, core, soft_reset_addr, sizeof(reset_value), noc_id);
        return architecture_impl_->get_soft_reset_risc_type(static_cast<uint32_t>(~reset_value));
    }

    uint32_t reset_value = 0;
    protocol_->read_data(&reset_value, core, soft_reset_addr, sizeof(reset_value), noc_id);
    return architecture_impl_->get_soft_reset_risc_type(reset_value);
}

}  // namespace tt::umd
