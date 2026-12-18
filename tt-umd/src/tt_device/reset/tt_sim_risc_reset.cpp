// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device/reset/tt_sim_risc_reset.hpp"

#include <tt-logger/tt-logger.hpp>

#include "arch/tensix_soft_reset_layout.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

TTSimRiscReset::TTSimRiscReset(
    TTDevice* device, tt::ARCH arch, bool inverted_reset_polarity, std::recursive_mutex& device_lock) :
    device_(device),
    soft_reset_layout_(get_tensix_soft_reset_layout(arch)),
    inverted_reset_polarity_(inverted_reset_polarity),
    device_lock_(device_lock) {
    UMD_ASSERT(device_ != nullptr, error::RuntimeError, "TTSimRiscReset requires a device.");
}

void TTSimRiscReset::update_reset_register(tt_xy_pair core, RiscType selected_riscs, bool set_bits) {
    std::lock_guard<std::recursive_mutex> lock(device_lock_);
    const uint64_t soft_reset_addr = soft_reset_layout_.address;
    const uint32_t soft_reset_update = soft_reset_layout_.to_register_bits(selected_riscs);
    // The coordinate arrives translated, so it is handed on as LITERAL.
    const CoreCoord translated_core{core.x, core.y};

    // Quasar holds its DM cores in reset with the bit cleared rather than set, and reads and writes
    // the register as 64 bits.
    if (inverted_reset_polarity_) {
        uint64_t reset_value = 0;
        device_->read_data(&reset_value, translated_core, soft_reset_addr, sizeof(reset_value));
        reset_value = set_bits ? (reset_value & ~static_cast<uint64_t>(soft_reset_update))
                               : (reset_value | static_cast<uint64_t>(soft_reset_update));
        device_->write_data(&reset_value, translated_core, soft_reset_addr, sizeof(reset_value));
        return;
    }

    uint32_t reset_value = 0;
    device_->read_data(&reset_value, translated_core, soft_reset_addr, sizeof(reset_value));
    reset_value = set_bits ? (reset_value | soft_reset_update) : (reset_value & ~soft_reset_update);
    device_->write_data(&reset_value, translated_core, soft_reset_addr, sizeof(reset_value));
}

void TTSimRiscReset::assert_risc_reset(tt_xy_pair core, RiscType selected_riscs, [[maybe_unused]] NocId noc_id) {
    log_debug(tt::LogEmulationDriver, "Sending 'assert_risc_reset' signal for risc_type {}", selected_riscs);
    update_reset_register(core, selected_riscs, /*set_bits=*/true);
}

// A simulator starts its RISCs together, so staggered_start has nothing to drive.
void TTSimRiscReset::deassert_risc_reset(
    tt_xy_pair core, RiscType selected_riscs, [[maybe_unused]] bool staggered_start, [[maybe_unused]] NocId noc_id) {
    log_debug(tt::LogEmulationDriver, "Sending 'deassert_risc_reset' signal for risc_type {}", selected_riscs);
    update_reset_register(core, selected_riscs, /*set_bits=*/false);
}

std::optional<RiscType> TTSimRiscReset::get_risc_reset_state(tt_xy_pair core, [[maybe_unused]] NocId noc_id) {
    std::lock_guard<std::recursive_mutex> lock(device_lock_);
    const uint64_t soft_reset_addr = soft_reset_layout_.address;
    const CoreCoord translated_core{core.x, core.y};

    // With inverted polarity a cleared bit means held in reset, so flip the bits before decoding.
    if (inverted_reset_polarity_) {
        uint64_t reset_value = 0;
        device_->read_data(&reset_value, translated_core, soft_reset_addr, sizeof(reset_value));
        return soft_reset_layout_.to_risc_type(static_cast<uint32_t>(~reset_value));
    }

    uint32_t reset_value = 0;
    device_->read_data(&reset_value, translated_core, soft_reset_addr, sizeof(reset_value));
    return soft_reset_layout_.to_risc_type(reset_value);
}

}  // namespace tt::umd
