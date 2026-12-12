// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device/reset/cce_risc_reset.hpp"

#include <fmt/format.h>

#include <array>
#include <cstddef>

#include "coordinates/att/spa_address.hpp"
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

// Chiplet-local targets of DMRISC remap entries 0..2 on a Mimir: config aperture, CCE0 SRAM (both
// CCE SRAMs follow it), GDDR.
constexpr uint64_t MIMIR_LOCAL_CONFIG = 0x0;
constexpr uint64_t MIMIR_LOCAL_CCE_SRAM = 0x4000'0000;
constexpr uint64_t MIMIR_LOCAL_GDDR = 0x8'0000'0000;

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

uint64_t spa_slot_size(const att::MapData& map, att::WindowClass role) {
    return map.windows[static_cast<size_t>(role)].local_address_limit();
}

}  // namespace

CceRiscReset::CceRiscReset(
    DeviceProtocol* protocol,
    const att::EndpointResolver* resolver,
    const att::MapData* spa_map,
    const SocArchDescriptor* descriptor) :
    protocol_(protocol), resolver_(resolver), spa_map_(spa_map), descriptor_(descriptor) {
    UMD_ASSERT(protocol_ != nullptr, error::RuntimeError, "CceRiscReset requires a DeviceProtocol.");
    UMD_ASSERT(resolver_ != nullptr, error::RuntimeError, "CceRiscReset requires an endpoint resolver.");
    UMD_ASSERT(spa_map_ != nullptr, error::RuntimeError, "CceRiscReset requires the package's SPA table.");
    UMD_ASSERT(descriptor_ != nullptr, error::RuntimeError, "CceRiscReset requires a SoC descriptor.");
}

void CceRiscReset::assert_risc_reset(tt_xy_pair core, RiscType selected_riscs, NocId noc_id) {
    const Cce cce = find_cce(core);
    const uint64_t harts = cce_hart_bits(selected_riscs);
    const bool uncore = cce.mimir && cce_selects_uncore(selected_riscs);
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
    const bool uncore = cce.mimir && cce_selects_uncore(selected_riscs);
    std::lock_guard<std::mutex> lock(reset_mutex_);
    if (uncore) {
        update_pf_ctrl_reset(cce, cce::PF_CTRL_RESET_UNCORE_BIT, /*release=*/true, noc_id);
        write_dmrisc_remap(cce, noc_id);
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
    if (cce.mimir && (released & cce::PF_CTRL_RESET_UNCORE_BIT) == 0) {
        held |= RiscType::NEO_DM_UNCORE;
    }
    return held;
}

CceRiscReset::Cce CceRiscReset::find_cce(tt_xy_pair core) const {
    const PackageLayout& layout = descriptor_->get_package_layout();
    if (const auto mimir_cce = layout.mimir_cce_at(core)) {
        return Cce{core, /*mimir=*/true, layout.mimirs[mimir_cce->first].instance};
    }
    if (layout.ethernet_chiplet_cce_at(core) != nullptr) {
        return Cce{core, /*mimir=*/false, 0};
    }
    UMD_THROW(error::RuntimeError, fmt::format("Core {} is not a CCE of this package.", core.str()));
}

uint64_t CceRiscReset::control_address(const Cce& cce, uint64_t offset) const {
    const att::WindowClass role = cce.mimir ? att::WindowClass::DRAM_CCE_CTRL : att::WindowClass::ETH_CCE_CTRL;
    const att::LocalRange& range = resolver_->map().local_range[static_cast<size_t>(role)];
    UMD_ASSERT(
        range.size != 0,
        error::RuntimeError,
        fmt::format("The address table declares no CCE control range for core {}.", cce.core.str()));
    return resolver_->resolve(
        cce.core, cce.mimir ? CoreType::DRAM : CoreType::ETH, range.base + offset, sizeof(uint64_t));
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

void CceRiscReset::write_dmrisc_remap(const Cce& cce, NocId noc_id) {
    struct Entry {
        uint64_t start;
        uint64_t end;
        uint64_t local_base;
    };

    const att::MapData& spa = *spa_map_;
    const uint32_t k = cce.mimir_instance;
    const std::array<Entry, 3> entries{{
        {att::spa::mimir_config(spa, k),
         att::spa::mimir_config(spa, k) + spa_slot_size(spa, att::WindowClass::FULL_TILE),
         MIMIR_LOCAL_CONFIG},
        {att::spa::mimir_cce_sram(spa, k, 0),
         att::spa::mimir_cce_sram(spa, k, 1) + spa_slot_size(spa, att::WindowClass::DRAM_CCE_L1),
         MIMIR_LOCAL_CCE_SRAM},
        {att::spa::gddr(spa, 0, k), att::spa::gddr(spa, 0, k) + att::spa::gddr_size(spa), MIMIR_LOCAL_GDDR},
    }};
    // The address registers keep bits 63:6; the addresses are 64-byte aligned, so each is written as is.
    for (uint32_t e = 0; e < entries.size(); ++e) {
        write_control(cce, cce::dmrisc_remap_offset(e, cce::DMRISC_REMAP_START), entries[e].start, noc_id);
        write_control(cce, cce::dmrisc_remap_offset(e, cce::DMRISC_REMAP_END), entries[e].end, noc_id);
        write_control(cce, cce::dmrisc_remap_offset(e, cce::DMRISC_REMAP_LOCAL_BASE), entries[e].local_base, noc_id);
        write_control(cce, cce::dmrisc_remap_offset(e, cce::DMRISC_REMAP_VALID), 1, noc_id);
    }
}

}  // namespace tt::umd
