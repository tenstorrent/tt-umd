// SPDX-FileCopyrightText: © 2024 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd-workload/chip/chip.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <tt-logger/tt-logger.hpp>
#include <utility>
#include <vector>

#include "tt-umd-utils/internal/tracy.hpp"
#include "tt-umd/arch/architecture_implementation.hpp"
#include "tt-umd/tt_device/firmware/device_firmware.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

Chip::Chip(tt::ARCH arch) { set_default_params(arch); }

Chip::Chip(const ChipInfo chip_info, tt::ARCH arch) : chip_info_(chip_info) { set_default_params(arch); }

// TODO: This will be moved to LocalChip.
void Chip::set_default_params(ARCH arch) {
    auto arch_impl = ArchitectureImplementation::create(arch);

    // Default initialize l1_address_params based on detected arch.
    l1_address_params = arch_impl->get_l1_address_params();

    // Default initialize dram_address_params based on detected arch.
    dram_address_params = arch_impl->get_dram_address_params();
}

void Chip::set_barrier_address_params(const BarrierAddressParams& barrier_address_params) {
    l1_address_params.tensix_l1_barrier_base = barrier_address_params.tensix_l1_barrier_base;
    l1_address_params.eth_l1_barrier_base = barrier_address_params.eth_l1_barrier_base;
    dram_address_params.DRAM_BARRIER_BASE = barrier_address_params.dram_barrier_base;
}

const ChipInfo& Chip::get_chip_info() { return chip_info_; }

// Only a chip whose host memory is pinned for its own DMA engine can serve these.
void Chip::dma_write_zero_copy(const SysmemBuffer&, size_t, size_t, CoreCoord, uint64_t) {
    UMD_THROW(error::RuntimeError, "Zero-copy DMA is not available on this chip.");
}

void Chip::dma_read_zero_copy(SysmemBuffer&, size_t, size_t, CoreCoord, uint64_t) {
    UMD_THROW(error::RuntimeError, "Zero-copy DMA is not available on this chip.");
}

void Chip::wait_chip_to_be_ready() {
    ZoneScopedC(tracy::Color::DarkGreen);
    wait_eth_cores_training();
    wait_dram_cores_training();
}

void Chip::wait_eth_cores_training(const std::chrono::milliseconds timeout_ms) {
    ZoneScopedC(tracy::Color::DarkGreen);
    auto timeout_left = timeout_ms;
    const std::vector<CoreCoord> eth_cores = get_soc_descriptor().get_cores(CoreType::ETH);
    TTDevice* tt_device = get_tt_device();
    for (const CoreCoord& eth_core : eth_cores) {
        const auto start = std::chrono::steady_clock::now();
        tt_device->wait_eth_core_training(eth_core, timeout_left);
        timeout_left -= std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    }
}

void Chip::wait_dram_cores_training(const std::chrono::milliseconds timeout_ms) {
    ZoneScopedC(tracy::Color::DarkGreen);
    TTDevice* tt_device = get_tt_device();
    const size_t dram_harvesting_mask = get_soc_descriptor().get_harvesting_masks().dram_harvesting_mask;
    const size_t chip_num_dram_channels = std::min(
        static_cast<size_t>(tt_device->get_architecture_implementation()->get_dram_banks_number()),
        get_soc_descriptor().get_dram_cores().size());
    for (size_t dram_channel = 0; dram_channel < chip_num_dram_channels; dram_channel++) {
        // Skip the check for harvested channels.
        if (dram_harvesting_mask & (size_t{1} << dram_channel)) {
            continue;
        }
        tt_device->wait_dram_channel_training(static_cast<uint32_t>(dram_channel));
    }
}

RiscType Chip::get_risc_reset_state(CoreCoord core) { return get_tt_device()->get_risc_reset_state(core); }

void Chip::assert_risc_reset(CoreCoord core, const RiscType selected_riscs) {
    get_tt_device()->assert_risc_reset(core, selected_riscs);
}

void Chip::deassert_risc_reset(CoreCoord core, const RiscType selected_riscs, bool staggered_start) {
    get_tt_device()->deassert_risc_reset(core, selected_riscs, staggered_start);
}

void Chip::assert_risc_reset(const RiscType selected_riscs) {
    ZoneScopedC(tracy::Color::DarkRed);
    for (const CoreCoord core : get_soc_descriptor().get_cores(CoreType::TENSIX)) {
        assert_risc_reset(core, selected_riscs);
    }
}

void Chip::deassert_risc_reset(const RiscType selected_riscs, bool staggered_start) {
    ZoneScopedC(tracy::Color::DarkGreen);
    for (const CoreCoord core : get_soc_descriptor().get_cores(CoreType::TENSIX)) {
        deassert_risc_reset(core, selected_riscs, staggered_start);
    }
}

int Chip::arc_msg(
    uint32_t msg_code,
    bool wait_for_done,
    const std::vector<uint32_t>& args,
    const std::chrono::milliseconds timeout_ms,
    uint32_t* return_3,
    uint32_t* return_4) {
    std::vector<uint32_t> arc_msg_return_values;
    if (return_3 != nullptr) {
        arc_msg_return_values.push_back(0);
    }

    if (return_4 != nullptr) {
        arc_msg_return_values.push_back(0);
    }

    // The ArcMessenger path this replaces read the thread-selected NOC itself; keep that.
    DeviceCommandResult result =
        get_tt_device()->send_device_command(msg_code, args, timeout_ms, get_selected_noc_id());
    const uint32_t exit_code = result.exit_code;
    for (size_t i = 0; i < arc_msg_return_values.size() && i < result.return_values.size(); i++) {
        arc_msg_return_values[i] = result.return_values[i];
    }

    if (return_3 != nullptr) {
        *return_3 = arc_msg_return_values[0];
    }

    if (return_4 != nullptr) {
        *return_4 = arc_msg_return_values[1];
    }

    return exit_code;
}

void Chip::advance_device_execution() {
    if (auto* td = get_tt_device()) {
        td->advance_device_execution();
    }
}

static ClockState to_clock_state(DevicePowerState state) {
    return state == DevicePowerState::BUSY ? ClockState::BUSY : ClockState::IDLE;
}

void Chip::set_clock_state(DevicePowerState state, ClockWait wait) {
    if (auto* tt_device = get_tt_device()) {
        tt_device->set_clock_state(to_clock_state(state), NocId::DEFAULT_NOC, wait);
    }
}

void Chip::wait_for_clock_state(DevicePowerState state) {
    if (auto* tt_device = get_tt_device()) {
        tt_device->wait_for_clock_state(to_clock_state(state));
    }
}

void Chip::set_power_domains(const PowerDomains& domains) {
    if (auto* tt_device = get_tt_device()) {
        tt_device->set_power_domains(domains);
    }
}

void Chip::noc_multicast_write(const void* src, size_t size, CoreCoord core_start, CoreCoord core_end, uint64_t addr) {
    get_tt_device()->write_to_core_range(src, size, core_start, core_end, addr, get_selected_noc_id());
}

void Chip::noc_multicast_write(const void* src, size_t size, uint64_t addr) {
    get_tt_device()->write_to_core_range(src, size, addr, get_selected_noc_id());
}

}  // namespace tt::umd
