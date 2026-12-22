// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device/reset/classic_tile_risc_reset.hpp"

#include "arch/tensix_soft_reset_layout.hpp"
#include "tt-umd/driver_atomics.hpp"
#include "tt-umd/tt_device/protocol/device_protocol.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

ClassicTileRiscReset::ClassicTileRiscReset(DeviceProtocol* device_protocol, tt::ARCH arch) :
    device_protocol_(device_protocol), soft_reset_layout_(get_tensix_soft_reset_layout(arch)) {
    UMD_ASSERT(device_protocol_ != nullptr, error::RuntimeError, "ClassicTileRiscReset requires a DeviceProtocol.");
}

void ClassicTileRiscReset::assert_risc_reset(tt_xy_pair core, RiscType selected_riscs, NocId noc_id) {
    std::lock_guard<std::mutex> lock(reset_register_mutex_);
    const uint32_t current_state = read_reset_register(core, noc_id);
    write_reset_register(core, current_state | soft_reset_layout_.to_register_bits(selected_riscs), noc_id);
}

void ClassicTileRiscReset::deassert_risc_reset(
    tt_xy_pair core, RiscType selected_riscs, bool staggered_start, NocId noc_id) {
    std::lock_guard<std::mutex> lock(reset_register_mutex_);
    const uint32_t current_state = read_reset_register(core, noc_id);
    // selected_riscs states which bits should be unset, hence the negation.
    uint32_t new_state = current_state & ~soft_reset_layout_.to_register_bits(selected_riscs);
    new_state |= staggered_start ? soft_reset_layout_.staggered_start_bits : 0;
    write_reset_register(core, new_state, noc_id);
}

std::optional<RiscType> ClassicTileRiscReset::get_risc_reset_state(tt_xy_pair core, NocId noc_id) {
    return soft_reset_layout_.to_risc_type(read_reset_register(core, noc_id));
}

uint32_t ClassicTileRiscReset::read_reset_register(tt_xy_pair core, NocId noc_id) {
    uint32_t value = 0;
    device_protocol_->read_ctrl(
        &value, core, soft_reset_layout_.address, sizeof(value), noc_id, RegisterAccessWidth::BITS32);
    return value;
}

void ClassicTileRiscReset::write_reset_register(tt_xy_pair core, uint32_t value, NocId noc_id) {
    device_protocol_->write_ctrl(
        &value, core, soft_reset_layout_.address, sizeof(value), noc_id, RegisterAccessWidth::BITS32);
    tt_driver_atomics::sfence();
}

}  // namespace tt::umd
