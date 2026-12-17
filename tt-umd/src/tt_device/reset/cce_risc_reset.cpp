// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device/reset/cce_risc_reset.hpp"

#include <fmt/format.h>

#include <cstddef>

#include "tt-umd/coordinates/att/att_map.hpp"
#include "tt-umd/coordinates/att/att_resolver.hpp"
#include "tt-umd/driver_atomics.hpp"
#include "tt-umd/package_layout.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/tt_device/protocol/device_protocol.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt_device/reset/cce_control.hpp"

namespace tt::umd {

// Names are prefixed: a unity build merges this anonymous namespace with those of its batch.
namespace {

constexpr uint64_t CCE_ALL_HART_BITS = ((uint64_t{1} << cce::NUM_HARTS) - 1) << 1;

bool cce_selects(RiscType selected, RiscType riscs) { return (selected & riscs) != RiscType::NONE; }

RiscType cce_dm(uint32_t hart) { return static_cast<RiscType>(static_cast<uint64_t>(RiscType::DM0) << hart); }

uint64_t cce_hart_bits(RiscType selected) {
    // ALL_NEO_DMS is DM0 | .. | DM7, so only the whole group selects every hart; any overlap would
    // also match a single DM.
    if (cce_selects(selected, RiscType::ALL | RiscType::ALL_DATA_MOVEMENT) ||
        (selected & RiscType::ALL_NEO_DMS) == RiscType::ALL_NEO_DMS) {
        return CCE_ALL_HART_BITS;
    }
    uint64_t bits = 0;
    if (cce_selects(selected, RiscType::BRISC)) {
        bits |= cce::pf_ctrl_reset_hart_bit(0);
    }
    if (cce_selects(selected, RiscType::NCRISC)) {
        bits |= cce::pf_ctrl_reset_hart_bit(1);
    }
    for (uint32_t hart = 0; hart < cce::NUM_HARTS; ++hart) {
        if (cce_selects(selected, cce_dm(hart))) {
            bits |= cce::pf_ctrl_reset_hart_bit(hart);
        }
    }
    return bits;
}

bool cce_selects_uncore(RiscType selected) {
    return cce_selects(selected, RiscType::ALL | RiscType::NEO_DM_UNCORE | RiscType::ALL_NEO_DMS_UNCORE);
}

}  // namespace

CceRiscReset::CceRiscReset(
    DeviceProtocol* protocol, const att::EndpointResolver* resolver, const SocArchDescriptor* descriptor) :
    protocol_(protocol), resolver_(resolver), descriptor_(descriptor) {
    UMD_ASSERT(protocol_ != nullptr, error::RuntimeError, "CceRiscReset requires a DeviceProtocol.");
    UMD_ASSERT(resolver_ != nullptr, error::RuntimeError, "CceRiscReset requires an endpoint resolver.");
    UMD_ASSERT(descriptor_ != nullptr, error::RuntimeError, "CceRiscReset requires a SoC descriptor.");
}

void CceRiscReset::assert_risc_reset(tt_xy_pair core, RiscType selected_riscs, NocId noc_id) {
    const Cce cce = find_cce(core);
    const uint64_t harts = cce_hart_bits(selected_riscs);
    const bool uncore = cce.dram_chiplet && cce_selects_uncore(selected_riscs);
    std::lock_guard<std::mutex> lock(reset_mutex_);
    if (harts != 0) {
        update_pf_ctrl_reset(cce, harts, /*release=*/false, noc_id);
    }
    if (uncore) {
        update_pf_ctrl_reset(cce, cce::PF_CTRL_RESET_UNCORE_BIT, /*release=*/false, noc_id);
    }
}

void CceRiscReset::deassert_risc_reset(
    tt_xy_pair core, RiscType selected_riscs, [[maybe_unused]] bool staggered_start, NocId noc_id) {
    const Cce cce = find_cce(core);
    const uint64_t harts = cce_hart_bits(selected_riscs);
    const bool uncore = cce.dram_chiplet && cce_selects_uncore(selected_riscs);
    std::lock_guard<std::mutex> lock(reset_mutex_);
    if (uncore) {
        update_pf_ctrl_reset(cce, cce::PF_CTRL_RESET_UNCORE_BIT, /*release=*/true, noc_id);
    }
    if (harts != 0) {
        update_pf_ctrl_reset(cce, harts, /*release=*/true, noc_id);
    }
}

std::optional<RiscType> CceRiscReset::get_risc_reset_state(tt_xy_pair core, NocId noc_id) {
    const Cce cce = find_cce(core);
    uint64_t released = 0;
    {
        std::lock_guard<std::mutex> lock(reset_mutex_);
        released = read_control(cce, cce::PF_CTRL_RESET_OFFSET, noc_id);
    }
    RiscType held = RiscType::NONE;
    for (uint32_t hart = 0; hart < cce::NUM_HARTS; ++hart) {
        if ((released & cce::pf_ctrl_reset_hart_bit(hart)) == 0) {
            held |= cce_dm(hart);
        }
    }
    if (cce.dram_chiplet && (released & cce::PF_CTRL_RESET_UNCORE_BIT) == 0) {
        held |= RiscType::NEO_DM_UNCORE;
    }
    return held;
}

CceRiscReset::Cce CceRiscReset::find_cce(tt_xy_pair core) const {
    const PackageLayout& layout = descriptor_->get_package_layout();
    if (const auto dram_chiplet_cce = layout.dram_chiplet_cce_at(core)) {
        return Cce{core, /*dram_chiplet=*/true};
    }
    if (layout.ethernet_chiplet_cce_at(core) != nullptr) {
        return Cce{core, /*dram_chiplet=*/false};
    }
    UMD_THROW(error::RuntimeError, fmt::format("Core {} is not a CCE of this package.", core.str()));
}

uint64_t CceRiscReset::control_address(const Cce& cce, uint64_t offset) const {
    const att::WindowClass role = cce.dram_chiplet ? att::WindowClass::DRAM_CCE_CTRL : att::WindowClass::ETH_CCE_CTRL;
    const att::LocalRange& range = resolver_->map().local_range[static_cast<size_t>(role)];
    UMD_ASSERT(
        range.size != 0,
        error::RuntimeError,
        fmt::format("The address table declares no CCE control range for core {}.", cce.core.str()));
    return resolver_->resolve(
        cce.core, cce.dram_chiplet ? CoreType::DRAM : CoreType::ETH, range.base + offset, sizeof(uint64_t));
}

uint64_t CceRiscReset::read_control(const Cce& cce, uint64_t offset, NocId noc_id) {
    uint64_t value = 0;
    protocol_->read_ctrl(
        &value, tt_xy_pair{0, 0}, control_address(cce, offset), sizeof(value), noc_id, RegisterAccessWidth::BITS64);
    return value;
}

void CceRiscReset::write_control(const Cce& cce, uint64_t offset, uint64_t value, NocId noc_id) {
    protocol_->write_ctrl(
        &value, tt_xy_pair{0, 0}, control_address(cce, offset), sizeof(value), noc_id, RegisterAccessWidth::BITS64);
    tt_driver_atomics::sfence();
}

void CceRiscReset::update_pf_ctrl_reset(const Cce& cce, uint64_t bits, bool release, NocId noc_id) {
    const uint64_t current = read_control(cce, cce::PF_CTRL_RESET_OFFSET, noc_id);
    write_control(cce, cce::PF_CTRL_RESET_OFFSET, release ? (current | bits) : (current & ~bits), noc_id);
}

}  // namespace tt::umd
