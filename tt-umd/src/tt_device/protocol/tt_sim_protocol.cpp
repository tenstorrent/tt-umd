// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd/tt_device/protocol/tt_sim_protocol.hpp"

#include <fmt/format.h>
#include <unistd.h>

#include "register_access.hpp"
#include "tt-umd/simulation/tt_sim_communicator.hpp"
#include "tt-umd/tt_device/simulation_tt_device.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt_device_model/simulation_tt_device_model.hpp"

namespace tt::umd {

TTSimProtocol::TTSimProtocol(SimulationTTDeviceModel* model) : model_(model) {}

void TTSimProtocol::attach(SimulationTTDevice* device, TTSimCommunicator* communicator, int chip_id) {
    device_ = device;
    communicator_ = communicator;
    chip_id_ = chip_id;
    mmio_id_ = process_local_mmio_id(chip_id);
    // The transport works from here on, so the architecture's own firmware can read this device
    // rather than a simulation firmware reporting defaults it cannot know.
    if (model_ != nullptr) {
        model_->use_arch_device_firmware();
    }
}

void TTSimProtocol::read_data(
    void* dst, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, [[maybe_unused]] IoOrdering ordering) {
    // The device's path already picks between the cached TLB window and direct tile access by
    // architecture -- Wormhole and Blackhole reach the NOC through the window, and tile access is
    // fatal on them; Quasar has no TLBs and uses tile access. Reaching that path rather than
    // duplicating it is what keeps both architectures served by one protocol.
    UMD_ASSERT(device_ != nullptr, error::RuntimeError, "TTSimProtocol used before it was attached to a device.");
    // That path configures its window from the thread-selected NOC, but the caller resolved the
    // coordinate for noc_id. Selecting it here keeps the transaction on the NOC its coordinate was
    // translated for, which is what PcieProtocol does by passing noc_id down to the window.
    NocIdSwitcher noc_switcher(noc_id);
    device_->noc_read_translated(core, addr, dst, size);
}

void TTSimProtocol::write_data(
    const void* src, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, [[maybe_unused]] IoOrdering ordering) {
    UMD_ASSERT(device_ != nullptr, error::RuntimeError, "TTSimProtocol used before it was attached to a device.");
    NocIdSwitcher noc_switcher(noc_id);
    device_->noc_write_translated(core, addr, src, size);
}

void TTSimProtocol::read_ctrl(
    void* dst, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) {
    read_registers_individually(*this, dst, core, addr, size, noc_id, width);
}

void TTSimProtocol::write_ctrl(
    const void* src, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) {
    write_registers_individually(*this, src, core, addr, size, noc_id, width);
}

bool TTSimProtocol::write_to_core_range(
    const void* /*src*/,
    tt_xy_pair /*core_start*/,
    tt_xy_pair /*core_end*/,
    uint64_t /*addr*/,
    size_t /*size*/,
    NocId /*noc_id*/) {
    return false;
}

int TTSimProtocol::get_mmio_id() { return mmio_id_; }

/* static */ int TTSimProtocol::process_local_mmio_id(int chip_id) {
    UMD_ASSERT(
        chip_id >= 0 && chip_id < 32,
        error::RuntimeError,
        fmt::format("A simulated chip id has to fit the 5-bit BDF device field; got {}.", chip_id));
    return (static_cast<int>(getpid()) << 5) | chip_id;
}

uint64_t TTSimProtocol::bar0_base() {
    if (!bar0_base_read_) {
        // Same read the device does when it starts its backend: the 64-bit BAR0 base out of config
        // space, with the attribute bits masked off.
        bar0_base_ = communicator_->pci_config_read32(0, 0x10);
        bar0_base_ |= static_cast<uint64_t>(communicator_->pci_config_read32(0, 0x14)) << 32;
        bar0_base_ &= ~15ull;
        bar0_base_read_ = true;
    }
    return bar0_base_;
}

void TTSimProtocol::bar_write32(uint32_t addr, uint32_t data) {
    communicator_->pci_mem_write_bytes(bar0_base() + addr, &data, sizeof(data));
}

uint32_t TTSimProtocol::bar_read32(uint32_t addr) {
    uint32_t data = 0;
    communicator_->pci_mem_read_bytes(bar0_base() + addr, &data, sizeof(data));
    return data;
}

int TTSimProtocol::get_numa_node() const { return -1; }

// A simulator has no physical link to train.
std::optional<uint32_t> TTSimProtocol::get_lane_count() const { return std::nullopt; }

std::optional<int> TTSimProtocol::get_physical_slot() const { return std::nullopt; }

// The address is the endpoint's BDF inside the simulator image; it reads 0:00.0 before attach() and in the
// multichip-ABI mode, which reaches chips by id rather than by BDF. The simulator sits on no board or host bus,
// so it has no subsystem ID, NUMA node, slot, trained link or IOMMU.
PcieDeviceInfo TTSimProtocol::get_device_info() const {
    const uint32_t bdf = communicator_ != nullptr ? communicator_->get_pci_bdf().value_or(0) : 0;
    return PcieDeviceInfo{
        .domain = 0,
        .bus = static_cast<uint16_t>((bdf >> 8) & 0xFF),
        .device = static_cast<uint16_t>((bdf >> 3) & 0x1F),
        .function = static_cast<uint16_t>(bdf & 0x7),
        .subsystem_id = 0,
        .numa_node = -1,
        .physical_slot = std::nullopt,
        .lane_count = std::nullopt,
        .iommu_enabled = false,
    };
}

void TTSimProtocol::set_power_state(PowerState /*state*/) {
    // A simulator models no power domains. Silently ignored rather than thrown: the firmware sets a
    // power state during startup, and refusing would fail bringup over something inconsequential.
}

// A simulator models no power domains.
bool TTSimProtocol::supports_power_state_requests() const { return false; }

void TTSimProtocol::set_power_state(uint16_t /*flags*/, uint16_t /*valid_flags*/) {}

}  // namespace tt::umd
