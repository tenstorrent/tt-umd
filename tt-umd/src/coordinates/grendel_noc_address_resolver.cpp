// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd/coordinates/grendel_noc_address_resolver.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <tt-logger/tt-logger.hpp>
#include <vector>

#include "tt-umd/arch/grendel_implementation.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

namespace {

constexpr uint64_t kDramChipletConfigLocalBase = 0x0;
constexpr uint64_t kDramChipletConfigSize = 0x8000000;
constexpr uint64_t kDramChipletGddrDramLocalBase = 0x800000000;
constexpr uint64_t kDramCceSramLocalBase = 0x40000000;
constexpr uint64_t kDramCceSramStride = 0x400000;
constexpr uint64_t kDramCceL1NocOffset = 0x2000000000ULL;

bool is_power_of_two(uint64_t value) { return value != 0 && (value & (value - 1)) == 0; }

void check_stride(uint64_t stride, const char* name) {
    UMD_ASSERT(
        is_power_of_two(stride),
        error::RuntimeError,
        fmt::format(
            "Grendel address window '{}' stride 0x{:x} is not a power of two. The ATT recovers the "
            "window index by slicing addr[mask-1:ep_idx], so the stride must be 1 << ep_idx.",
            name,
            stride));
}

void check_offset(uint64_t offset, uint64_t stride, const char* name) {
    UMD_ASSERT(
        offset < stride,
        error::RuntimeError,
        fmt::format(
            "Offset 0x{:x} does not fit the Grendel '{}' window granule of 0x{:x} bytes; it would "
            "carry into the next window slot and target a different core.",
            offset,
            name,
            stride));
}

}  // namespace

GrendelAddressWindows chiplet_local_address_windows(const SocDescriptor& soc_descriptor) {
    const std::vector<CoreCoord> smc_cores = soc_descriptor.get_cores(CoreType::SMC, CoordSystem::NOC0);
    UMD_ASSERT(
        smc_cores.size() == 1 || smc_cores.size() == 2,
        error::RuntimeError,
        fmt::format("A DRAM chiplet package descriptor must carry one or two SMC cores, found {}.", smc_cores.size()));
    UMD_ASSERT(
        soc_descriptor.get_num_dram_channels() == smc_cores.size(),
        error::RuntimeError,
        fmt::format(
            "A package with {} DRAM chiplets must expose {} DRAM channels (one per DRAM chiplet), found {}.",
            smc_cores.size(),
            smc_cores.size(),
            soc_descriptor.get_num_dram_channels()));

    GrendelAddressWindows windows{};
    windows.config_base = kDramChipletConfigLocalBase;
    windows.config_stride = kDramChipletConfigSize;
    windows.quasar_origin_x = static_cast<uint32_t>(smc_cores.front().x);
    windows.quasar_origin_y = static_cast<uint32_t>(smc_cores.front().y);
    windows.mesh_x_size = static_cast<uint32_t>(smc_cores.size());
    windows.mesh_y_size = 1;
    windows.dram_base = kDramChipletGddrDramLocalBase;
    windows.dram_stride = soc_descriptor.get_arch_descriptor().get_dram_bank_size();
    // The 0x2000000000 tag stays on this path. The package ATT uses the real CCE SRAM window.
    windows.dram_l1_noc_offset = kDramCceL1NocOffset;
    windows.dram_l1_base = kDramCceSramLocalBase;
    windows.dram_l1_stride = kDramCceSramStride;
    windows.dram_l1_size = kDramCceSramStride;
    windows.dram_chiplet_config_base = kDramChipletConfigLocalBase;
    windows.dram_chiplet_config_stride = kDramChipletConfigSize;

    const tt_xy_pair grid = soc_descriptor.get_grid_size(CoreType::SMC);
    windows.neo_x_start = std::max<uint32_t>(static_cast<uint32_t>(grid.x), 1) + 1;
    windows.neo_y_start = std::max<uint32_t>(static_cast<uint32_t>(grid.y), 1) + 1;
    windows.neo_x_count = 1;
    windows.neo_y_count = 1;
    return windows;
}

GrendelAddressWindows address_windows_for(const SocDescriptor& soc_descriptor) {
    if (soc_descriptor.get_arch_descriptor().get_grendel_address_space() == GrendelAddressSpace::ChipletLocal) {
        return chiplet_local_address_windows(soc_descriptor);
    }
    // The package table is the qsr.s1 default, including CCE SRAM, DRAM chiplet config and SMC. DRAM bank
    // size stays the table's 8 GiB stride; the descriptor's dram_bank_size is the chiplet-local one.
    return GrendelAddressWindows{};
}

bool GrendelAddressWindows::is_in_neo_grid(uint32_t noc0_x, uint32_t noc0_y) const {
    return noc0_x >= neo_x_start && noc0_x < neo_x_start + neo_x_count && noc0_y >= neo_y_start &&
           noc0_y < neo_y_start + neo_y_count;
}

uint64_t GrendelAddressWindows::tensix_l1_address(uint32_t noc0_x, uint32_t noc0_y, uint64_t offset) const {
    UMD_ASSERT(
        is_in_neo_grid(noc0_x, noc0_y),
        error::RuntimeError,
        fmt::format(
            "Core ({}, {}) is outside the NEO grid x=[{}, {}] y=[{}, {}] and has no L1 window.",
            noc0_x,
            noc0_y,
            neo_x_start,
            neo_x_start + neo_x_count - 1,
            neo_y_start,
            neo_y_start + neo_y_count - 1));
    check_offset(offset, neo_l1_stride, "TensixNEO L1");
    const uint64_t index =
        static_cast<uint64_t>(noc0_y - neo_y_start) * neo_x_count + static_cast<uint64_t>(noc0_x - neo_x_start);
    return neo_l1_base + index * neo_l1_stride + offset;
}

bool GrendelAddressWindows::is_in_mesh(uint32_t noc0_x, uint32_t noc0_y) const {
    return noc0_x >= quasar_origin_x && noc0_x < quasar_origin_x + mesh_x_size && noc0_y >= quasar_origin_y &&
           noc0_y < quasar_origin_y + mesh_y_size;
}

uint64_t GrendelAddressWindows::config_address(uint32_t noc0_x, uint32_t noc0_y, uint64_t offset) const {
    // Cores outside the Quasar mesh have no slot in this window's expansion. That includes the
    // Peripheral I/O chiplet column (package x=11) and the DRAM chiplet D2D ingress rows (package y=0 and y=7), which
    // the soc descriptor also lists as cores -- they are reached through their own windows, so
    // falling through to a config index here would alias onto an unrelated Quasar tile.
    UMD_ASSERT(
        is_in_mesh(noc0_x, noc0_y),
        error::RuntimeError,
        fmt::format(
            "Core ({}, {}) is outside the Quasar mesh x=[{}, {}] y=[{}, {}] and has no config "
            "aperture in this window.",
            noc0_x,
            noc0_y,
            quasar_origin_x,
            quasar_origin_x + mesh_x_size - 1,
            quasar_origin_y,
            quasar_origin_y + mesh_y_size - 1));
    check_offset(offset, config_stride, "per-tile config");
    const uint64_t tile_id = static_cast<uint64_t>(noc0_y - quasar_origin_y) * mesh_x_size + (noc0_x - quasar_origin_x);
    return config_base + tile_id * config_stride + offset;
}

uint64_t GrendelAddressWindows::dram_address(uint32_t channel, uint64_t offset) const {
    check_offset(offset, dram_stride, "DRAM chiplet GDDR");
    return dram_base + static_cast<uint64_t>(channel) * dram_stride + offset;
}

uint64_t GrendelAddressWindows::dram_cce_control_address(
    uint32_t channel, uint32_t location, uint64_t dram_cce_local_offset) const {
    // CCE1 is one 16 MiB tile above CCE0 inside the DRAM chiplet config aperture. On a chiplet-local package
    // that aperture is chiplet-local 0. On the package ATT it is 0x1300000000 per DRAM chiplet.
    const uint64_t local = static_cast<uint64_t>(location) * grendel::CCE_WITHIN_TILE_STRIDE + dram_cce_local_offset;
    UMD_ASSERT(
        dram_chiplet_config_stride != 0 && local < dram_chiplet_config_stride,
        error::RuntimeError,
        fmt::format(
            "CCE control offset 0x{:x} at location {} does not fit the DRAM chiplet config window of 0x{:x}.",
            dram_cce_local_offset,
            location,
            dram_chiplet_config_stride));
    return dram_chiplet_config_base + static_cast<uint64_t>(channel) * dram_chiplet_config_stride + local;
}

bool GrendelAddressWindows::is_dram_l1_address(uint64_t address) const {
    return dram_l1_size != 0 && address >= dram_l1_noc_offset && address - dram_l1_noc_offset < dram_l1_size;
}

uint64_t GrendelAddressWindows::dram_l1_address(uint32_t channel, uint64_t address) const {
    UMD_ASSERT(
        is_dram_l1_address(address),
        error::RuntimeError,
        fmt::format(
            "Address 0x{:x} is outside the DRAM-core L1 window [0x{:x}, 0x{:x}).",
            address,
            dram_l1_noc_offset,
            dram_l1_noc_offset + dram_l1_size));
    return dram_l1_base + static_cast<uint64_t>(channel) * dram_l1_stride + (address - dram_l1_noc_offset);
}

void GrendelAddressWindows::validate() const {
    check_stride(neo_l1_stride, "TensixNEO L1");
    check_stride(config_stride, "per-tile config");
    check_stride(dram_stride, "DRAM chiplet GDDR");
    if (dram_l1_size != 0) {
        check_stride(dram_l1_stride, "DRAM-core L1");
        UMD_ASSERT(
            dram_l1_size <= dram_l1_stride,
            error::RuntimeError,
            "Grendel address windows: DRAM-core L1 size must not exceed its channel stride.");
        UMD_ASSERT(
            dram_l1_noc_offset >= dram_stride,
            error::RuntimeError,
            "Grendel address windows: DRAM-core L1 tag must not overlap bank-relative GDDR addresses.");
    }
    UMD_ASSERT(
        mesh_x_size > 0 && mesh_y_size > 0,
        error::RuntimeError,
        "Grendel address windows: the Quasar mesh extent must be non-zero.");
    UMD_ASSERT(
        neo_x_count > 0 && neo_y_count > 0,
        error::RuntimeError,
        "Grendel address windows: the NEO grid extent must be non-zero.");
}

namespace {

const EtherChipletCore* ether_chiplet_core_at(const SocDescriptor& soc_descriptor, tt_xy_pair coord) {
    const EtherChiplet& ether_chiplet = soc_descriptor.get_arch_descriptor().get_ether_chiplet();
    for (const EtherChipletCore& core : ether_chiplet.cores) {
        if (core.coord == coord) {
            return &core;
        }
    }
    return nullptr;
}

tt_xy_pair ether_chiplet_noc0_coord(const SocDescriptor& soc_descriptor, const CoreCoord& core) {
    if (core.coord_system == CoordSystem::LITERAL) {
        return tt_xy_pair(core.x, core.y);
    }
    return tt_xy_pair(soc_descriptor.translate_coord_to(core, CoordSystem::NOC0));
}

const EtherChipletCore& require_ether_chiplet_core(const SocDescriptor& soc_descriptor, const CoreCoord& core) {
    const EtherChipletCore* found =
        ether_chiplet_core_at(soc_descriptor, ether_chiplet_noc0_coord(soc_descriptor, core));
    UMD_ASSERT(
        found != nullptr,
        error::RuntimeError,
        fmt::format("Core ({}, {}) is not a Peripheral I/O chiplet ethernet core.", core.x, core.y));
    return *found;
}

}  // namespace

uint64_t GrendelNocAddressResolver::eth_cce_sram_address(const CoreCoord& core, uint64_t offset) const {
    const EtherChiplet& ether_chiplet = soc_descriptor_->get_arch_descriptor().get_ether_chiplet();
    const EtherChipletCore& found = require_ether_chiplet_core(*soc_descriptor_, core);
    const uint64_t region_size = soc_descriptor_->get_arch_descriptor().get_eth_l1_size();
    // A core's SRAM is addressed by an offset in [0, region_size), or by the CCE's native view, where its SRAM sits
    // at eth_cce * region_size (4 MiB for CCE1). Firmware and kernels are linked at native addresses.
    const uint64_t native_base = static_cast<uint64_t>(found.eth_cce) * region_size;
    if (offset >= native_base && offset - native_base < region_size) {
        offset -= native_base;
    }
    UMD_ASSERT(
        ether_chiplet.local_window.has_value() && ether_chiplet.tile_stride.has_value() && region_size > 0 &&
            offset < region_size,
        error::RuntimeError,
        fmt::format(
            "Peripheral I/O chiplet SRAM offset 0x{:x} on core ({}, {}) does not fit the 0x{:x} region.",
            offset,
            core.x,
            core.y,
            region_size));
    return *ether_chiplet.local_window + static_cast<uint64_t>(found.hsio) * *ether_chiplet.tile_stride +
           static_cast<uint64_t>(found.eth_cce) * region_size + offset;
}

uint64_t GrendelNocAddressResolver::eth_cce_control_address(const CoreCoord& core, uint64_t register_offset) const {
    const EtherChiplet& ether_chiplet = soc_descriptor_->get_arch_descriptor().get_ether_chiplet();
    const EtherChipletCore& found = require_ether_chiplet_core(*soc_descriptor_, core);
    UMD_ASSERT(
        ether_chiplet.tile_stride.has_value() && register_offset < grendel::CCE_WITHIN_TILE_STRIDE,
        error::RuntimeError,
        fmt::format(
            "Peripheral I/O chiplet control offset 0x{:x} on core ({}, {}) does not fit one CCE control slot.",
            register_offset,
            core.x,
            core.y));
    return grendel::ETHER_CHIPLET_HSIO0_LOCAL_BASE + static_cast<uint64_t>(found.hsio) * *ether_chiplet.tile_stride +
           static_cast<uint64_t>(found.eth_cce) * grendel::CCE_WITHIN_TILE_STRIDE + register_offset;
}

uint64_t GrendelNocAddressResolver::dram_cce_control_address(
    const CoreCoord& core, uint64_t dram_cce_local_offset) const {
    // Chips flatten a CoreCoord to an xy_pair before the control plane sees it, so the coordinate
    // arrives TRANSLATED even when its coord_system field says otherwise.
    const CoreCoord logical =
        soc_descriptor_->translate_coord_to(tt_xy_pair(core.x, core.y), CoordSystem::TRANSLATED, CoordSystem::LOGICAL);
    return windows_.dram_cce_control_address(
        static_cast<uint32_t>(logical.x), static_cast<uint32_t>(logical.y), dram_cce_local_offset);
}

GrendelNocAddressResolver::GrendelNocAddressResolver(
    const SocDescriptor& soc_descriptor, const GrendelAddressWindows& windows) :
    soc_descriptor_(&soc_descriptor), windows_(windows) {
    windows_.validate();
}

uint64_t GrendelNocAddressResolver::to_flat_address(const CoreCoord& core, uint64_t offset, NocId noc_id) const {
    // SMN has its own ATT instance and its own window set (including the bit-52 global prefix), so
    // it is not resolved here. Today SYSTEM_NOC accesses are dispatched by the backend's special
    // read/write hook before reaching this resolver, so this is a safety net rather than a path.
    UMD_ASSERT(
        noc_id != NocId::SYSTEM_NOC,
        error::RuntimeError,
        "System NOC (SMN) accesses are not resolved through the NOC ATT global windows.");

    // A LITERAL coordinate is already device-ready by contract (the socket path forwards
    // client-translated coordinates verbatim), so take it as NOC0 without re-translating.
    const tt_xy_pair noc0_xy = (core.coord_system == CoordSystem::LITERAL)
                                   ? tt_xy_pair(core.x, core.y)
                                   : tt_xy_pair(soc_descriptor_->translate_coord_to(core, CoordSystem::NOC0));

    // The window follows from the core type, never from the coordinate: on qsr.s1 the south D2D
    // ingress rows overlap legitimate config-window tiles, so range checks would misroute them.
    // LITERAL coordinates arrive with CoreType::UNSPECIFIED, so ask the descriptor what sits there.
    CoreType core_type = core.core_type;
    if (core_type == CoreType::UNSPECIFIED) {
        core_type = soc_descriptor_->get_coord_at(noc0_xy, CoordSystem::NOC0).core_type;
    }

    const auto x = static_cast<uint32_t>(noc0_xy.x);
    const auto y = static_cast<uint32_t>(noc0_xy.y);

    // Every branch logs the window it picked and the index within it. The wire carries the target
    // twice -- as (x, y) and encoded in the address -- and nothing downstream cross-checks them, so
    // when an access lands on the wrong core this line is what says whether the driver's choice of
    // window, its index, or the backend is at fault.
    if (core_type == CoreType::DRAM) {
        // The descriptor's DRAM channel map is the authority for which GDDR window a core belongs
        // to; LOGICAL x is the channel and LOGICAL y the subchannel.
        const CoreCoord logical = soc_descriptor_->translate_coord_to(
            CoreCoord(noc0_xy, CoreType::DRAM, CoordSystem::NOC0), CoordSystem::LOGICAL);
        const auto channel = static_cast<uint32_t>(logical.x);
        const auto location = static_cast<uint32_t>(logical.y);
        const auto locations_per_channel = static_cast<uint32_t>(soc_descriptor_->get_grid_size(CoreType::DRAM).y);
        if (windows_.is_dram_l1_address(offset)) {
            const uint32_t l1_index = channel * locations_per_channel + location;
            const uint64_t address = windows_.dram_l1_address(l1_index, offset);
            log_debug(
                tt::LogUMD,
                "Grendel ATT: core ({}, {}) type {} -> DRAM-core L1 window, channel {} (subchannel {}), "
                "tagged address 0x{:x} -> flat 0x{:x}",
                x,
                y,
                to_str(core_type),
                channel,
                logical.y,
                offset,
                address);
            return address;
        }
        const uint64_t address = windows_.dram_address(channel, offset);
        log_debug(
            tt::LogUMD,
            "Grendel ATT: core ({}, {}) type {} -> DRAM chiplet GDDR window, channel {} (subchannel {}), "
            "offset 0x{:x} -> flat 0x{:x}",
            x,
            y,
            to_str(core_type),
            channel,
            logical.y,
            offset,
            address);
        return address;
    }

    if (core_type == CoreType::ETH &&
        ether_chiplet_core_at(*soc_descriptor_, tt_xy_pair(noc0_xy.x, noc0_xy.y)) != nullptr) {
        const uint64_t address = eth_cce_sram_address(CoreCoord(noc0_xy, CoreType::ETH, CoordSystem::NOC0), offset);
        log_debug(
            tt::LogUMD,
            "Grendel ATT: core ({}, {}) type {} -> Peripheral I/O chiplet SRAM, offset 0x{:x} -> flat 0x{:x}",
            x,
            y,
            to_str(core_type),
            offset,
            address);
        return address;
    }

    if ((core_type == CoreType::TENSIX || core_type == CoreType::WORKER) && windows_.is_in_neo_grid(x, y)) {
        const uint64_t index = (y - windows_.neo_y_start) * windows_.neo_x_count + (x - windows_.neo_x_start);
        const uint64_t address = windows_.tensix_l1_address(x, y, offset);
        log_debug(
            tt::LogUMD,
            "Grendel ATT: core ({}, {}) type {} -> TensixNEO L1 window, slot {}, offset 0x{:x} -> flat 0x{:x}",
            x,
            y,
            to_str(core_type),
            index,
            offset,
            address);
        return address;
    }

    // Everything else (router, dispatch, ARC, PCIe, security, L2CPU, and Tensix tiles outside the
    // NEO grid) is reached through its per-tile config aperture.
    // config_address() validates the core is in the mesh, so it runs before the index is derived --
    // an out-of-mesh coordinate would underflow the subtraction below.
    const uint64_t address = windows_.config_address(x, y, offset);
    const uint64_t tile_id = (y - windows_.quasar_origin_y) * windows_.mesh_x_size + (x - windows_.quasar_origin_x);
    log_debug(
        tt::LogUMD,
        "Grendel ATT: core ({}, {}) type {} -> per-tile config window, tile_id {}, offset 0x{:x} -> flat 0x{:x}",
        x,
        y,
        to_str(core_type),
        tile_id,
        offset,
        address);
    return address;
}

}  // namespace tt::umd
