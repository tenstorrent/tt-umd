// SPDX-FileCopyrightText: © 2024 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd/tt_device/tt_device.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <thread>
#include <tt-logger/tt-logger.hpp>
#include <utility>

#include "noc_access.hpp"
#include "tt-umd-utils/internal/tracy.hpp"
#include "tt-umd/arch/architecture_implementation.hpp"
#include "tt-umd/arch/architecture_tlbs.hpp"
#include "tt-umd/arch/grendel_implementation.hpp"
#include "tt-umd/arch/wormhole_implementation.hpp"
#include "tt-umd/coordinates/att/att_resolver.hpp"
#include "tt-umd/coordinates/grendel_noc_address_resolver.hpp"
#include "tt-umd/driver_atomics.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/pcie/silicon_tlb_window.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/soc_arch_descriptor_factory.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/tt_device/firmware/device_firmware.hpp"
#include "tt-umd/tt_device/hang_detection/hang_detector.hpp"
#include "tt-umd/tt_device/protocol/device_protocol.hpp"
#include "tt-umd/tt_device/protocol/dma_interface.hpp"
#include "tt-umd/tt_device/protocol/jtag_interface.hpp"
#include "tt-umd/tt_device/protocol/pcie_interface.hpp"
#include "tt-umd/tt_device/protocol/peer_dma_interface.hpp"
#include "tt-umd/tt_device/protocol/remote_interface.hpp"
#include "tt-umd/tt_device/remote_communication.hpp"
#include "tt-umd/tt_device/reset/risc_reset.hpp"
#include "tt-umd/tt_device/tt_device_error.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/communication_protocol.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/risc_type.hpp"
#include "tt-umd/types/telemetry.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt-umd/utils/common.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt-umd/utils/semver.hpp"
#include "tt-umd/utils/timeouts.hpp"
#include "tt_device/protocol/pcie_protocol.hpp"
#include "tt_device/protocol/remote_protocol.hpp"
#include "utils.hpp"

namespace tt::umd {
namespace {

std::optional<uint32_t> mimir_cce_channel(TTDevice &device, CoreCoord core) {
    const tt::ARCH arch = device.get_arch();
    if (arch != tt::ARCH::QUASAR && arch != tt::ARCH::GRENDEL) {
        return std::nullopt;
    }

    // Chips flatten the caller's CoreCoord to an xy_pair before reaching here, so the coordinate
    // arrives LITERAL. Treat it as TRANSLATED explicitly rather than trusting coord_system.
    const SocDescriptor &soc = device.get_soc_descriptor();
    const tt_xy_pair core_xy(core.x, core.y);
    if (!soc.is_core_of_type(core_xy, CoreType::DRAM, CoordSystem::TRANSLATED)) {
        return std::nullopt;
    }

    // Logical DRAM is (channel, location): a Mimir is one channel carrying both its CCEs.
    return static_cast<uint32_t>(soc.translate_coord_to(core_xy, CoordSystem::TRANSLATED, CoordSystem::LOGICAL).x);
}

bool keraunos_ethernet(TTDevice &device, CoreCoord core) {
    const tt::ARCH arch = device.get_arch();
    if (arch != tt::ARCH::QUASAR && arch != tt::ARCH::GRENDEL) {
        return false;
    }
    const SocDescriptor &soc = device.get_soc_descriptor();
    const tt_xy_pair core_xy(core.x, core.y);
    if (!soc.is_core_of_type(core_xy, CoreType::ETH, CoordSystem::TRANSLATED)) {
        return false;
    }
    const KeraunosChiplet &keraunos = soc.get_arch_descriptor().get_keraunos();
    const tt_xy_pair noc0 = soc.translate_coord_to(core_xy, CoordSystem::TRANSLATED, CoordSystem::NOC0);
    for (const KeraunosCore &entry : keraunos.cores) {
        if (entry.coord == noc0) {
            return true;
        }
    }
    return false;
}

}  // namespace

// A register-width write at the start of a CCE's SRAM on a Keraunos ethernet core programs that
// CCE's tt_cluster_ctrl reset-vector plane. Hart 0 (the boot vector) is broadcast to all eight harts
// of that CCE so they share the same entry point.
bool TTDevice::apply_keraunos_reset_vector_write(const void *mem_ptr, CoreCoord core, uint64_t addr, size_t size) {
    // The SRAM clear is one large store at the same address. Only a register-width write is the vector.
    // The vector plane is the start of the core's CCE SRAM, in either the 0-based or the native (eth_cce * 4 MiB) view.
    const uint32_t eth_cce_in_core =
        get_soc_descriptor().get_arch_descriptor().get_keraunos().eth_cces_per_core > 1
            ? static_cast<uint32_t>(addr / grendel::KERAUNOS_CCE_SRAM_SIZE)
            : 0;
    const uint64_t vector_offset = addr % grendel::KERAUNOS_CCE_SRAM_SIZE;
    if (size > sizeof(uint64_t) || vector_offset >= grendel::CCE_NUM_HARTS * grendel::CCE_HART_RESET_VECTOR_STRIDE) {
        return false;
    }
    if (!keraunos_ethernet(*this, core) || grendel_address_resolver_ == nullptr ||
        eth_cce_in_core >= get_soc_descriptor().get_arch_descriptor().get_keraunos().eth_cces_per_core) {
        return false;
    }

    uint64_t reset_vector = 0;
    std::memcpy(&reset_vector, mem_ptr, size);
    const uint32_t first_hart = static_cast<uint32_t>(vector_offset / grendel::CCE_HART_RESET_VECTOR_STRIDE);
    const uint32_t last_hart = (vector_offset == 0) ? (grendel::CCE_NUM_HARTS - 1) : first_hart;
    for (uint32_t hart = first_hart; hart <= last_hart; ++hart) {
        const uint64_t flat = grendel_address_resolver_->keraunos_control_address(
            core, hart * grendel::CCE_HART_RESET_VECTOR_STRIDE, eth_cce_in_core);
        write_flat_address(flat, &reset_vector, sizeof(reset_vector));
    }
    tt_driver_atomics::sfence();
    return true;
}

bool TTDevice::apply_cce_reset_vector_write(const void *mem_ptr, CoreCoord core, uint64_t addr, size_t size) {
    if (apply_keraunos_reset_vector_write(mem_ptr, core, addr, size)) {
        return true;
    }
    if (!grendel::is_mimir_cce_reset_vector_addr(addr)) {
        return false;
    }
    if (!mimir_cce_channel(*this, core).has_value()) {
        return false;
    }

    // The vector is a local CPU address, and every CCE sees its own SRAM at the same place, so the
    // caller's single value applies unchanged to all of them. Only the register address is per-CCE.
    uint64_t reset_vector = 0;
    std::memcpy(&reset_vector, mem_ptr, std::min(size, sizeof(reset_vector)));

    const uint64_t hart_offset = addr - grendel::CCE_RESET_VECTOR_BASE;
    const uint32_t first_hart = static_cast<uint32_t>(hart_offset / grendel::CCE_HART_RESET_VECTOR_STRIDE);
    const uint32_t last_hart = (hart_offset == 0) ? (grendel::CCE_NUM_HARTS - 1) : first_hart;
    for (uint32_t hart = first_hart; hart <= last_hart; ++hart) {
        write_mimir_reset_vector_register(core, hart, reset_vector);
    }
    tt_driver_atomics::sfence();
    return true;
}

void TTDevice::write_mimir_reset_vector_register(CoreCoord core, uint32_t hart, uint64_t reset_vector) {
    const uint64_t register_addr = grendel::CCE_RESET_VECTOR_BASE + hart * grendel::CCE_HART_RESET_VECTOR_STRIDE;
    write_mimir_local(core, register_addr, &reset_vector, sizeof(reset_vector));
}

void TTDevice::write_mimir_dmrisc_remap_entry(
    CoreCoord core, uint32_t entry, uint64_t region_start, uint64_t region_end, uint64_t local_base) {
    const uint64_t entry_addr = grendel::CCE_DMRISC_REMAP_BASE + entry * grendel::CCE_DMRISC_REMAP_ENTRY_STRIDE;
    auto write_reg = [&](uint64_t offset, uint64_t value) {
        write_mimir_local(core, entry_addr + offset, &value, sizeof(value));
    };
    // Address registers store the byte address >> 6 in bits [63:6]. A 64-byte-aligned address
    // written as itself lands in that field.
    write_reg(0x00, region_start);
    write_reg(0x08, region_end);
    write_reg(0x10, local_base);
    const uint64_t valid = 1;
    write_reg(0x18, valid);
}

void TTDevice::program_mimir_dmrisc_remap(CoreCoord core, uint32_t channel) {
    // The SPA instance comes from the descriptor. A descriptor that omits mimir_channels (the
    // Quasar simulation packages) still numbers the instance by DRAM channel.
    uint32_t instance = channel;
    const auto &channels = get_soc_descriptor().get_arch_descriptor().get_mimir_channels();
    if (!channels.empty()) {
        UMD_ASSERT(
            channel < channels.size(),
            error::RuntimeError,
            fmt::format("CCE channel {} is outside the {} mimir_channels entries.", channel, channels.size()));
        instance = channels[channel].instance;
    }

    const auto entries = mimir_cce_dmrisc_remap_entries(GrendelAddressWindows{}, instance);
    for (uint32_t entry = 0; entry < entries.size(); ++entry) {
        write_mimir_dmrisc_remap_entry(
            core, entry, entries[entry].region_start, entries[entry].region_end, entries[entry].local_base);
    }
}

void TTDevice::release_mimir_uncore_for_firmware_load(CoreCoord core) {
    const auto channel = mimir_cce_channel(*this, core);
    if (!channel.has_value()) {
        return;
    }
    // Harts stay held. The DMRISC block only answers once the uncore is released.
    apply_mimir_pf_ctrl_reset(core, /*hart_bits=*/0, /*release=*/true, /*reset_uncore=*/true);
    program_mimir_dmrisc_remap(core, *channel);
    tt_driver_atomics::sfence();
}

void TTDevice::apply_keraunos_hart_reset(CoreCoord core, uint64_t hart_bits, bool release) {
    UMD_ASSERT(
        grendel_address_resolver_ != nullptr,
        error::RuntimeError,
        "Keraunos hart reset requires the chiplet-local address resolver.");
    // RiscType names eight harts. Selecting all of them moves every CCE the core spans; a single
    // hart is one of CCE0's.
    const uint64_t all_harts = grendel::cce_hart_release_bits(RiscType::ALL);
    const uint32_t eth_cces =
        hart_bits == all_harts ? get_soc_descriptor().get_arch_descriptor().get_keraunos().eth_cces_per_core : 1;
    for (uint32_t eth_cce_in_core = 0; eth_cce_in_core < eth_cces; ++eth_cce_in_core) {
        const uint64_t flat = grendel_address_resolver_->keraunos_control_address(
            core, grendel::KERAUNOS_CCE_PF_CTRL_RESET_OFFSET, eth_cce_in_core);
        uint64_t current = 0;
        read_flat_address(flat, &current, sizeof(current));
        uint64_t next = current;
        if (release) {
            next |= hart_bits;
        } else {
            next &= ~hart_bits;
        }
        write_flat_address(flat, &next, sizeof(next));
    }
}

void TTDevice::apply_mimir_pf_ctrl_reset(CoreCoord core, uint64_t hart_bits, bool release, bool reset_uncore) {
    const uint64_t addr = grendel::CCE_PF_CTRL_RESET_BASE;
    uint64_t current = 0;
    read_mimir_local(core, addr, &current, sizeof(current));
    uint64_t next = current;
    // Bit 0 is the uncore. Same polarity as the hart bits: 1 = released.
    if (reset_uncore) {
        if (release) {
            next |= grendel::CCE_UNCORE_RELEASED;
        } else {
            next &= ~grendel::CCE_UNCORE_RELEASED;
        }
    }
    if (hart_bits != 0) {
        if (release) {
            next |= hart_bits;
        } else {
            next &= ~hart_bits;
        }
    }
    write_mimir_local(core, addr, &next, sizeof(next));
}

void TTDevice::set_grendel_address_resolver(GrendelNocAddressResolver *resolver) {
    grendel_address_resolver_ = resolver;
}

void TTDevice::read_flat_address(uint64_t addr, void * /*dst*/, size_t size) {
    UMD_THROW(
        error::RuntimeError,
        fmt::format("Flat read of {} bytes at 0x{:x} is not implemented for this device.", size, addr));
}

void TTDevice::write_flat_address(uint64_t addr, const void * /*src*/, size_t size) {
    UMD_THROW(
        error::RuntimeError,
        fmt::format("Flat write of {} bytes at 0x{:x} is not implemented for this device.", size, addr));
}

void TTDevice::read_mimir_local(CoreCoord core, uint64_t mimir_local_offset, void *dst, size_t size) {
    UMD_ASSERT(
        grendel_address_resolver_ != nullptr,
        error::RuntimeError,
        "CCE control requires the Mimir-local address resolver.");
    const uint64_t flat = grendel_address_resolver_->mimir_cce_control_address(core, mimir_local_offset);
    read_flat_address(flat, dst, size);
}

void TTDevice::write_mimir_local(CoreCoord core, uint64_t mimir_local_offset, const void *src, size_t size) {
    UMD_ASSERT(
        grendel_address_resolver_ != nullptr,
        error::RuntimeError,
        "CCE control requires the Mimir-local address resolver.");
    const uint64_t flat = grendel_address_resolver_->mimir_cce_control_address(core, mimir_local_offset);
    write_flat_address(flat, src, size);
}

/* static */ void TTDevice::set_sigbus_safe_handler(bool set_safe_handler) {
    SiliconTlbWindow::set_sigbus_safe_handler(set_safe_handler);
}

TTDevice::TTDevice(std::unique_ptr<TTDeviceModel> model) : model_(std::move(model)) {}

DeviceFirmware *TTDevice::get_device_firmware() const { return model_->get_device_firmware(); }

void TTDevice::init_device(const std::chrono::milliseconds timeout_ms, NocId noc) {
    ZoneScopedC(tracy::Color::DarkGreen);
    if (model_->get_pcie_interface() != nullptr) {
        is_bus_hung();
    }
    // The hang detector is an optional component, so a model that provides none simply skips the check.
    // Going through is_noc_hung() rather than the detector directly picks up its warning for a
    // protocol that cannot run the check at all.
    const NocId hang_check_noc = is_selected_noc1() ? NocId::NOC1 : NocId::NOC0;
    if (model_->get_hang_detector() != nullptr && is_noc_hung(hang_check_noc, HangAction::RETURN)) {
        UMD_THROW(error::NocHangError, *this, hang_check_noc);
    }
    init_firmware(timeout_ms, noc);
    construct_soc_descriptor(model_->get_shared_soc_arch_descriptor(), get_selected_noc_id());
}

void TTDevice::init_firmware(const std::chrono::milliseconds timeout_ms, [[maybe_unused]] NocId noc) {
    ZoneScopedC(tracy::Color::DarkGreen);
    // Waits for the firmware and builds the components that read what it publishes; the model's
    // firmware owns them, and the accessors lend them onward.
    get_device_firmware()->init_firmware(timeout_ms, get_selected_noc_id());
}

DeviceCommandResult TTDevice::send_device_command(
    uint32_t msg_code, const std::vector<uint32_t> &args, std::chrono::milliseconds timeout, NocId noc) {
    return get_device_firmware()->send_device_command(msg_code, args, timeout, noc);
}

/* static */ std::unique_ptr<TTDevice> TTDevice::create(
    int device_number,
    IODeviceType device_type,
    bool use_safe_api,
    const std::shared_ptr<SocArchDescriptor> &soc_arch_descriptor) {
    return create_tt_device(device_number, device_type, use_safe_api, soc_arch_descriptor);
}

std::unique_ptr<TTDevice> TTDevice::create(
    std::unique_ptr<RemoteCommunication> remote_communication,
    const std::shared_ptr<SocArchDescriptor> &soc_arch_descriptor) {
    return create_tt_device(std::move(remote_communication), soc_arch_descriptor);
}

#ifdef TT_UMD_BUILD_SIMULATION
std::unique_ptr<TTDevice> TTDevice::create_simulation_remote(
    std::unique_ptr<RemoteCommunication> remote_communication, const SocDescriptor &soc_descriptor) {
    return create_simulation_remote_tt_device(std::move(remote_communication), soc_descriptor);
}
#endif  // TT_UMD_BUILD_SIMULATION

ArchitectureImplementation *TTDevice::get_architecture_implementation() { return model_->get_architecture_impl(); }

SystemMemoryAllocator *TTDevice::get_system_memory_allocator() { return model_->get_system_memory_allocator(); }

// Returns nullptr rather than throwing when the device has no remote transport, for backward compatibility.
// Temporary, until the API reports absence explicitly (tl::expected or std::optional).
RemoteCommunication *TTDevice::get_remote_communication() {
    RemoteInterface *remote_interface = model_->get_remote_interface();
    return remote_interface == nullptr ? nullptr : remote_interface->get_remote_communication();
}

void TTDevice::set_power_state(PowerState state, NocId noc) { get_device_firmware()->set_power_state(state, noc); }

void TTDevice::set_clock_state(ClockState state, NocId /*noc*/) {
    // The per-arch overrides this replaces ignored the parameter and let ArcMessenger route on the
    // thread-selected NOC; keep that until the parameter is honored end-to-end.
    get_device_firmware()->set_clock_state(state, get_selected_noc_id());
}

bool TTDevice::get_noc_translation_enabled(NocId noc) const {
    // The overrides this replaces routed their device reads per the thread-selected NOC (via the
    // TTDevice accessors); keep that.
    return get_device_firmware()->get_noc_translation_enabled(get_selected_noc_id());
}

DeviceProtocol *TTDevice::get_device_protocol() { return model_->get_device_protocol(); }

PcieInterface *TTDevice::get_pcie_interface() { return model_->get_pcie_interface(); }

DmaInterface *TTDevice::get_dma_interface() const {
    DmaInterface *dma_interface = model_->get_dma_interface();
    if (!dma_interface) {
        UMD_THROW(error::RuntimeError, "DMA interface is not available for this device.");
    }
    return dma_interface;
}

JtagInterface *TTDevice::get_jtag_interface() {
    JtagInterface *jtag_interface = model_->get_jtag_interface();
    if (!jtag_interface) {
        UMD_THROW(error::RuntimeError, "JTAG interface is not available for this device.");
    }
    return jtag_interface;
}

RemoteInterface *TTDevice::get_remote_interface() {
    RemoteInterface *remote_interface = model_->get_remote_interface();
    if (!remote_interface) {
        UMD_THROW(error::RuntimeError, "Remote interface is not available for this device.");
    }
    return remote_interface;
}

tt::ARCH TTDevice::get_arch() const { return model_->get_architecture_impl()->get_architecture(); }

bool TTDevice::is_bus_hung(std::uint32_t data_read, TTDevice::HangAction action) {
    HangDetector *hang_detector = model_->get_hang_detector();
    if (hang_detector == nullptr) {
        UMD_THROW(error::RuntimeError, "HangDetector is not available for this device.");
    }
    auto result = hang_detector->is_bus_hung(data_read);
    if (!result.has_value()) {
        log_warning(LogUMD, "Bus hang detection is not supported for this device.");
        return false;
    }
    if (result.value()) {
        if (action == TTDevice::HangAction::THROW) {
            UMD_THROW(error::BusHangError, *this, data_read);
        }
        return true;
    }
    return false;
}

bool TTDevice::is_noc_hung(NocId noc, TTDevice::HangAction action) {
    HangDetector *hang_detector = model_->get_hang_detector();
    if (hang_detector == nullptr) {
        UMD_THROW(error::RuntimeError, "HangDetector is not available for this device.");
    }
    auto result = hang_detector->is_noc_hung(noc);
    if (!result.has_value()) {
        log_warning(LogUMD, "NOC hang detection is not supported for this device.");
        return false;
    }
    if (result.value()) {
        if (action == TTDevice::HangAction::THROW) {
            UMD_THROW(error::NocHangError, *this, noc);
        }
        return true;
    }
    return false;
}

std::unique_ptr<IoWindow> TTDevice::create_io_window(
    TargetIoWindowConfig target, HostIoWindowConfig host, IoOrdering ordering) {
    // A grid is only addressable in the translated space: without it the corners name NOC coordinates,
    // which harvesting shifts, so the rectangle they bound is not the one the caller asked for.
    UMD_ASSERT(
        !target.core_end.has_value() || get_soc_descriptor().get_noc_translation_enabled(),
        error::RuntimeError,
        "Multicast not implemented for devices without NOC translation enabled.");

    // Resolved before the model is asked, so every window sees the same target whoever builds it.
    if (!target.noc.has_value()) {
        target.noc = get_selected_noc_id();
    }

    std::unique_ptr<IoWindow> window = model_->create_io_window(target, host, ordering);
    UMD_ASSERT(window != nullptr, error::RuntimeError, "I/O windows are not supported on this device.");
    return window;
}

std::vector<AccessPointId> TTDevice::get_access_points() const { return model_->get_access_points(); }

std::optional<uint64_t> TTDevice::get_flat_address(
    AccessPointId access_point, CoreCoord core, WindowFlags flags, IoOrdering ordering, uint64_t offset) const {
    return model_->get_flat_address(
        access_point, resolve_coordinate(core, NocId::DEFAULT_NOC), flags, ordering, offset);
}

void TTDevice::read_data(void *mem_ptr, CoreCoord core, uint64_t addr, size_t size, NocId noc, IoOrdering ordering) {
    ZoneScopedC(tracy::Color::Orange);
    const auto [xy, target] = resolve_target(core, addr, size, noc);
    get_device_protocol()->read_data(mem_ptr, xy, target, size, noc, ordering);
}

void TTDevice::write_data(
    const void *mem_ptr, CoreCoord core, uint64_t addr, size_t size, NocId noc, IoOrdering ordering) {
    ZoneScopedC(tracy::Color::Orange);
    if (apply_cce_reset_vector_write(mem_ptr, core, addr, size)) {
        return;
    }
    const auto [xy, target] = resolve_target(core, addr, size, noc);
    get_device_protocol()->write_data(mem_ptr, xy, target, size, noc, ordering);
}

void TTDevice::read_ctrl(
    void *mem_ptr, CoreCoord core, uint64_t addr, size_t size, NocId noc, RegisterAccessWidth width) {
    ZoneScopedC(tracy::Color::Orange);
    validate_register_access_width(get_arch(), width);
    const auto [xy, target] = resolve_target(core, addr, size, noc);
    get_device_protocol()->read_ctrl(mem_ptr, xy, target, size, noc, width);
}

void TTDevice::write_ctrl(
    const void *mem_ptr, CoreCoord core, uint64_t addr, size_t size, NocId noc, RegisterAccessWidth width) {
    ZoneScopedC(tracy::Color::Orange);
    if (apply_cce_reset_vector_write(mem_ptr, core, addr, size)) {
        return;
    }
    validate_register_access_width(get_arch(), width);
    const auto [xy, target] = resolve_target(core, addr, size, noc);
    get_device_protocol()->write_ctrl(mem_ptr, xy, target, size, noc, width);
}

bool TTDevice::wait_dram_channel_training(
    const uint32_t dram_channel, const std::chrono::milliseconds timeout_ms, NocId noc) {
    ZoneScopedC(tracy::Color::DarkGreen);
    return get_device_firmware()->wait_dram_channel_training(dram_channel, timeout_ms, get_selected_noc_id());
}

bool TTDevice::wait_eth_core_training(CoreCoord eth_core, const std::chrono::milliseconds timeout_ms, NocId noc) {
    ZoneScopedC(tracy::Color::DarkGreen);
    const NocId tls_noc = get_selected_noc_id();
    return get_device_firmware()->wait_eth_core_training(resolve_coordinate(eth_core, tls_noc), timeout_ms, tls_noc);
}

FirmwareTelemetryReader *TTDevice::get_firmware_telemetry_reader() const {
    FirmwareTelemetryReader *telemetry_reader = model_->get_firmware_telemetry_reader();
    if (telemetry_reader == nullptr) {
        UMD_THROW(error::UninitializedDeviceError, *this);
    }
    return telemetry_reader;
}

FirmwareInfoProvider *TTDevice::get_firmware_info_provider() const {
    FirmwareInfoProvider *info_provider = model_->get_firmware_info_provider();
    if (info_provider == nullptr) {
        UMD_THROW(error::UninitializedDeviceError, *this);
    }
    return info_provider;
}

std::unique_ptr<DeviceEventReader> TTDevice::create_event_reader() { return model_->create_event_reader(); }

FirmwareBundleVersion TTDevice::get_firmware_version(NocId noc) {
    return get_firmware_info_provider()->get_firmware_version(noc);
}

void TTDevice::wait_for_non_mmio_flush(NocId noc) {
    if (model_->get_remote_interface() == nullptr) {
        return;
    }
    get_remote_interface()->get_remote_communication()->wait_for_non_mmio_flush(get_selected_noc_id());
}

bool TTDevice::is_remote() const { return model_->get_remote_interface() != nullptr; }

// A simulation model reaches its device in-process, so it has no protocol and no communication
// device to be addressed within.
int TTDevice::get_communication_device_id() const {
    DeviceProtocol *device_protocol = model_->get_device_protocol();
    return device_protocol != nullptr ? device_protocol->get_mmio_id() : -1;
}

// Derived from the transport the device actually has, rather than stored: exactly one of these
// interfaces is present, and a remote device reports the transport of the local device it is
// reached through.
IODeviceType TTDevice::get_communication_device_type() const {
    if (model_->get_pcie_interface() != nullptr) {
        return IODeviceType::PCIe;
    }
    if (model_->get_jtag_interface() != nullptr) {
        return IODeviceType::JTAG;
    }
    RemoteInterface *remote_interface = model_->get_remote_interface();
    if (remote_interface != nullptr) {
        return remote_interface->get_remote_communication()->get_local_device()->get_communication_device_type();
    }
    return IODeviceType::UNDEFINED;
}

int TTDevice::get_numa_node() const {
    const PcieInterface *pcie_interface = model_->get_pcie_interface();
    return pcie_interface != nullptr ? pcie_interface->get_numa_node() : -1;
}

BoardType TTDevice::get_board_type() const { return get_board_type_from_board_id(get_board_id()); }

uint64_t TTDevice::get_refclk_counter(NocId noc) const {
    return get_device_firmware()->get_refclk_counter(get_selected_noc_id());
}

uint64_t TTDevice::get_board_id() const { return get_firmware_info_provider()->get_board_id().value_or(0); }

double TTDevice::get_asic_temperature(NocId noc) const {
    return get_firmware_info_provider()->get_asic_temperature().value_or(0.0);
}

uint8_t TTDevice::get_asic_location() const { return get_firmware_info_provider()->get_asic_location().value_or(0); }

ChipInfo TTDevice::get_chip_info(NocId noc) {
    // The overrides this replaces read harvesting through ArcMessenger, which routed on the
    // thread-selected NOC; keep that.
    return get_device_firmware()->get_chip_info(get_selected_noc_id());
}

uint32_t TTDevice::get_max_clock_freq(NocId noc) const {
    return get_firmware_info_provider()->get_max_clock_freq().value_or(0);
}

uint32_t TTDevice::get_clock_freq(NocId noc) const {
    const std::optional<uint32_t> aiclk = get_firmware_info_provider()->get_clock_freq(get_selected_noc_id());
    if (!aiclk.has_value()) {
        UMD_THROW(error::RuntimeError, "AICLK telemetry not available for this device.");
    }
    return *aiclk;
}

uint32_t TTDevice::get_min_clock_freq(NocId noc) const { return model_->get_architecture_impl()->get_min_clock_freq(); }

void TTDevice::advance_device_execution() {
    model_->advance_device_execution();
    if (model_->get_remote_interface() != nullptr) {
        get_remote_interface()->get_remote_communication()->get_local_device()->advance_device_execution();
    }
}

RiscType TTDevice::get_risc_reset_state(CoreCoord core, NocId noc) {
    std::optional<RiscType> state = get_risc_reset()->get_risc_reset_state(resolve_coordinate(core, noc), noc);
    if (!state.has_value()) {
        UMD_THROW(error::RuntimeError, "RISC reset state cannot be read on this device.");
    }
    return *state;
}

RiscReset *TTDevice::get_risc_reset() {
    RiscReset *risc_reset = model_->get_risc_reset();
    if (!risc_reset) {
        UMD_THROW(error::RuntimeError, "RISC reset control is not available for this device.");
    }
    return risc_reset;
}

void TTDevice::assert_risc_reset(CoreCoord core, const RiscType selected_riscs, NocId noc) {
    if (keraunos_ethernet(*this, core)) {
        // Bring-up released the uncore and holds the cores. A mask that also holds the uncore
        // stalls the AXI master, and that stall survives a new client. RiscType::ALL moves harts
        // only. A mask with no hart bits is a no-op rather than a Tensix soft reset.
        const uint64_t hart_bits = grendel::cce_hart_release_bits(selected_riscs);
        if (hart_bits != 0) {
            apply_keraunos_hart_reset(core, hart_bits, /*release=*/false);
        }
        tt_driver_atomics::sfence();
        return;
    }
    if (mimir_cce_channel(*this, core).has_value()) {
        const uint64_t hart_bits = grendel::cce_hart_release_bits(selected_riscs);
        // RiscType::ALL on a Quasar worker resets the DM harts and then the DM uncore.
        // A CCE full reset follows that order. A partial hart selection does not touch uncore.
        const bool reset_uncore = selected_riscs == RiscType::ALL;
        if (hart_bits != 0) {
            apply_mimir_pf_ctrl_reset(core, hart_bits, /*release=*/false, /*reset_uncore=*/false);
        }
        if (reset_uncore) {
            apply_mimir_pf_ctrl_reset(core, /*hart_bits=*/0, /*release=*/false, /*reset_uncore=*/true);
        }
        tt_driver_atomics::sfence();
        return;
    }
    get_risc_reset()->assert_risc_reset(resolve_coordinate(core, noc), selected_riscs, noc);
}

void TTDevice::deassert_risc_reset(CoreCoord core, const RiscType selected_riscs, bool staggered_start, NocId noc) {
    if (keraunos_ethernet(*this, core)) {
        // No DMRISC remap on Keraunos, and the uncore stays as bring-up set it.
        const uint64_t hart_bits = grendel::cce_hart_release_bits(selected_riscs);
        if (hart_bits != 0) {
            apply_keraunos_hart_reset(core, hart_bits, /*release=*/true);
        }
        tt_driver_atomics::sfence();
        return;
    }
    if (const auto channel = mimir_cce_channel(*this, core)) {
        const uint64_t hart_bits = grendel::cce_hart_release_bits(selected_riscs);
        // Release uncore before the harts, matching the Quasar worker RiscType::ALL order.
        const bool reset_uncore = selected_riscs == RiscType::ALL;
        if (reset_uncore) {
            // Uncore first, then DMRISC while the harts are still held, then the harts. Asserting
            // the uncore drops the remap block; the entries have to be written again before any
            // hart runs.
            apply_mimir_pf_ctrl_reset(core, /*hart_bits=*/0, /*release=*/true, /*reset_uncore=*/true);
            program_mimir_dmrisc_remap(core, *channel);
        }
        if (hart_bits != 0) {
            apply_mimir_pf_ctrl_reset(core, hart_bits, /*release=*/true, /*reset_uncore=*/false);
        }
        tt_driver_atomics::sfence();
        return;
    }
    get_risc_reset()->deassert_risc_reset(resolve_coordinate(core, noc), selected_riscs, staggered_start, noc);
}

void TTDevice::write_to_core_range(
    const void *src, size_t size, CoreCoord core_start, CoreCoord core_end, uint64_t addr, NocId noc) {
    ZoneScopedC(tracy::Color::Orange);
    xy_pair translated_start = resolve_coordinate(core_start, noc);
    xy_pair translated_end = resolve_coordinate(core_end, noc);
    // A NOC multicast covers a rectangle of translated coordinates, which only a device with NOC translation has;
    // any other device writes core by core.
    bool multicast_success =
        get_soc_descriptor().get_noc_translation_enabled() &&
        get_device_protocol()->write_to_core_range(src, translated_start, translated_end, addr, size, noc);

    log_trace(
        LogUMD,
        "Multicast on {} chip write to cores {} - {} {}",
        is_remote() ? "remote" : "local",
        translated_start.str(),
        translated_end.str(),
        multicast_success ? "succeeded" : "failed, running unicast fallback.");

    // We need to flush the writes in case of remote communication.
    if (multicast_success && is_remote()) {
        get_remote_communication()->wait_for_non_mmio_flush(get_selected_noc_id());
    }

    if (multicast_success) {
        return;
    }

    multicast_write_via_unicast(src, size, core_start, core_end, addr, noc);
    if (is_remote()) {
        get_remote_communication()->wait_for_non_mmio_flush(get_selected_noc_id());
    }
}

void TTDevice::write_to_core_range(const void *src, size_t size, uint64_t addr, NocId noc) {
    auto [start, end] =
        get_soc_descriptor().get_bounding_rectangle((noc == NocId::NOC0) ? CoordSystem::NOC0 : CoordSystem::NOC1);
    write_to_core_range(src, size, start, end, addr, noc);
}

void TTDevice::multicast_write_via_unicast(
    const void *src, size_t size, CoreCoord core_start, CoreCoord core_end, uint64_t addr, NocId noc) {
    CoreCoord translated_start = resolve_coordinate(core_start, noc);
    CoreCoord translated_end = resolve_coordinate(core_end, noc);
    size_t x_min = std::min(translated_start.x, translated_end.x);
    size_t x_max = std::max(translated_start.x, translated_end.x);
    size_t y_min = std::min(translated_start.y, translated_end.y);
    size_t y_max = std::max(translated_start.y, translated_end.y);

    // Unicast to every non-harvested Tensix core inside the rectangle. Each core is resolved on the same NOC as the
    // bounds, since without NOC translation NOC1 addresses cores by mirrored coordinates.
    for (const CoreCoord &core : get_soc_descriptor().get_cores(CoreType::TENSIX)) {
        const xy_pair resolved = resolve_coordinate(core, noc);
        if (resolved.x >= x_min && resolved.x <= x_max && resolved.y >= y_min && resolved.y <= y_max) {
            write_data(src, core, addr, size, noc);
        }
    }
}

int TTDevice::export_dmabuf(CoreCoord core, uint64_t addr, size_t size, IoOrdering ordering, NocId noc) {
    PeerDmaInterface *peer_dma_interface = model_->get_peer_dma_interface();
    if (!peer_dma_interface) {
        UMD_THROW(error::RuntimeError, "Exporting a dma-buf is not supported for this device.");
    }
    return peer_dma_interface->export_window(resolve_coordinate(core, noc), addr, size, ordering, noc);
}

std::unique_ptr<PeerWindow> TTDevice::export_window_to_device(
    int device_id, CoreCoord core, uint64_t addr, size_t size, IoOrdering ordering, NocId noc, WindowFlags flags) {
    PeerDmaInterface *peer_dma_interface = model_->get_peer_dma_interface();
    if (!peer_dma_interface) {
        UMD_THROW(error::RuntimeError, "Exporting a window to another device is not supported for this device.");
    }
    return peer_dma_interface->export_window_to_device(
        device_id, resolve_coordinate(core, noc), addr, size, ordering, noc, flags);
}

void TTDevice::dma_write(const void *src, uint64_t dst_addr, size_t size, CoreCoord core, NocId noc) {
    ZoneScopedC(tracy::Color::MediumPurple);
    if (is_remote()) {
        UMD_THROW(error::RuntimeError, "DMA write not supported for remote device.");
    }
    // Returns true if DMA transfer succeeded, false if DMA is not available.
    bool dma_success = get_dma_interface()->dma_write(src, dst_addr, size, resolve_coordinate(core, noc), noc);
    if (dma_success) {
        return;
    }

    // DMA unavailable, fall back to regular write.
    write_data(src, core, dst_addr, size, noc);
}

void TTDevice::dma_read(void *dst, uint64_t src_addr, size_t size, CoreCoord core, NocId noc) {
    ZoneScopedC(tracy::Color::MediumPurple);
    if (is_remote()) {
        UMD_THROW(error::RuntimeError, "DMA read from device not supported for remote device.");
    }
    // Returns true if DMA transfer succeeded, false if DMA is not available.
    bool dma_success = get_dma_interface()->dma_read(dst, src_addr, size, resolve_coordinate(core, noc), noc);
    if (dma_success) {
        return;
    }

    // DMA unavailable, fall back to regular read.
    read_data(dst, core, src_addr, size, noc);
}

void TTDevice::dma_write_to_core_range(
    const void *src, uint64_t dst_addr, size_t size, CoreCoord core_start, CoreCoord core_end, NocId noc) {
    ZoneScopedC(tracy::Color::MediumPurple);
    if (is_remote()) {
        UMD_THROW(error::RuntimeError, "DMA write to core range not supported for remote device.");
    }
    // Returns true if DMA transfer succeeded, false if DMA is not available.
    bool dma_success = get_dma_interface()->dma_multicast_write(
        src, dst_addr, size, resolve_coordinate(core_start, noc), resolve_coordinate(core_end, noc), noc);

    if (dma_success) {
        return;
    }

    // DMA unavailable, fall back to regular multicast write.
    write_to_core_range(src, size, core_start, core_end, dst_addr, noc);
}

void TTDevice::dma_read_zero_copy(uint64_t dst_iova, uint64_t src_addr, size_t size, CoreCoord core, NocId noc) {
    ZoneScopedC(tracy::Color::MediumPurple);
    if (is_remote()) {
        UMD_THROW(error::RuntimeError, "DMA zero-copy read not supported for remote device.");
    }
    bool dma_success =
        get_dma_interface()->dma_read_zero_copy(dst_iova, src_addr, size, resolve_coordinate(core, noc), noc);
    if (!dma_success) {
        UMD_THROW(error::RuntimeError, "DMA zero-copy read failed: no DMA buffer allocated for this device.");
    }
}

void TTDevice::dma_write_zero_copy(uint64_t src_iova, uint64_t dst_addr, size_t size, CoreCoord core, NocId noc) {
    ZoneScopedC(tracy::Color::MediumPurple);
    if (is_remote()) {
        UMD_THROW(error::RuntimeError, "DMA zero-copy write not supported for remote device.");
    }
    bool dma_success =
        get_dma_interface()->dma_write_zero_copy(src_iova, dst_addr, size, resolve_coordinate(core, noc), noc);
    if (!dma_success) {
        UMD_THROW(error::RuntimeError, "DMA zero-copy write failed: no DMA buffer allocated for this device.");
    }
}

void TTDevice::dma_write_to_core_range_zero_copy(
    uint64_t src_iova, uint64_t dst_addr, size_t size, CoreCoord core_start, CoreCoord core_end, NocId noc) {
    ZoneScopedC(tracy::Color::MediumPurple);
    if (is_remote()) {
        UMD_THROW(error::RuntimeError, "DMA zero-copy write to core range not supported for remote device.");
    }
    bool dma_success = get_dma_interface()->dma_multicast_write_zero_copy(
        src_iova, dst_addr, size, resolve_coordinate(core_start, noc), resolve_coordinate(core_end, noc), noc);
    if (!dma_success) {
        UMD_THROW(
            error::RuntimeError, "DMA zero-copy write to core range failed: no DMA buffer allocated for this device.");
    }
}

bool TTDevice::dma_write_zero_copy_start(uint64_t src_iova, uint64_t dst_addr, size_t size, CoreCoord core, NocId noc) {
    if (is_remote()) {
        UMD_THROW(error::RuntimeError, "DMA zero-copy write not supported for remote device.");
    }
    return get_dma_interface()->dma_write_zero_copy_start(src_iova, dst_addr, size, resolve_coordinate(core, noc), noc);
}

bool TTDevice::dma_read_zero_copy_start(uint64_t dst_iova, uint64_t src_addr, size_t size, CoreCoord core, NocId noc) {
    if (is_remote()) {
        UMD_THROW(error::RuntimeError, "DMA zero-copy read not supported for remote device.");
    }
    return get_dma_interface()->dma_read_zero_copy_start(dst_iova, src_addr, size, resolve_coordinate(core, noc), noc);
}

DmaTransferState TTDevice::dma_write_zero_copy_check() { return get_dma_interface()->dma_write_zero_copy_check(); }

DmaTransferState TTDevice::dma_read_zero_copy_check() { return get_dma_interface()->dma_read_zero_copy_check(); }

size_t TTDevice::dma_zero_copy_max_size(uint64_t device_addr) const {
    return get_dma_interface()->dma_zero_copy_max_size(device_addr);
}

const SocDescriptor &TTDevice::get_soc_descriptor() const {
    if (!soc_descriptor_.has_value()) {
        UMD_THROW(error::UninitializedDeviceError, *this);
    }
    return soc_descriptor_.value();
}

void TTDevice::construct_soc_descriptor(const std::shared_ptr<SocArchDescriptor> &soc_arch_descriptor, NocId noc) {
    if (soc_arch_descriptor == nullptr) {
        soc_descriptor_ = SocDescriptor(create_soc_arch_descriptor(get_arch()), get_chip_info(noc));
    } else {
        soc_descriptor_ = SocDescriptor(soc_arch_descriptor, get_chip_info(noc));
    }
}

void TTDevice::set_soc_descriptor(const SocDescriptor &soc_descriptor) {
    if (soc_descriptor_.has_value()) {
        UMD_THROW(error::RuntimeError, "SocDescriptor cannot be re-assgined to TTDevice.");
    }
    soc_descriptor_ = soc_descriptor;
}

// Wormhole and Blackhole carry the destination out of band, so the pair is the resolved coordinate
// and the caller's address unchanged. Quasar is the opposite: its NOC decodes a flat address into a
// destination, so the coordinate is folded into the address and the coordinate on the wire becomes
// the origin.
//
// A LITERAL coordinate is never folded. It already means "device-ready by contract" to both
// resolve_coordinate() and att::resolve_core(), which is what lets a caller address a system
// physical range directly on an architecture that otherwise resolves by coordinate.
std::pair<xy_pair, uint64_t> TTDevice::resolve_target(CoreCoord core, uint64_t addr, size_t size, NocId noc) const {
    const att::EndpointResolver *resolver = model_->get_endpoint_resolver();

    // No resolver, or an address the caller states is already device-ready: nothing to fold.
    if (resolver == nullptr || core.coord_system == CoordSystem::LITERAL) {
        return {resolve_coordinate(core, noc), addr};
    }

    // What the fold produces is a system physical address, and only NOC0 routes one. The caller
    // chooses the address space with noc further down, so folding for SYSTEM_NOC would hand a
    // system physical address to the device-local aperture and land somewhere else entirely. A
    // device-local target names itself, so it arrives LITERAL and has already returned above.
    UMD_ASSERT(
        noc != NocId::SYSTEM_NOC,
        error::RuntimeError,
        fmt::format(
            "A folded address is system physical and only NOC0 carries one, so {} cannot be reached with core {}; "
            "address a device-local target with a LITERAL coordinate.",
            noc_to_str(noc),
            core.str()));

    // The fold consumes the coordinate, so what travels is the origin: a Quasar address names its
    // own target and the protocol below refuses a coordinate that claims otherwise.
    //
    // The descriptor is only consulted to translate a coordinate into NOC0, or to look up a core
    // type the caller left unspecified. A caller supplying both has already said everything the
    // resolver asks for, and reaching for the descriptor anyway would make every folded access
    // depend on init_device() having run -- a precondition the I/O path should not carry, and
    // one an architecture whose firmware cannot report chip info may never satisfy.
    if (core.coord_system == CoordSystem::NOC0 && core.core_type != CoreType::UNSPECIFIED) {
        return {xy_pair(0, 0), resolver->resolve(tt_xy_pair(core.x, core.y), core.core_type, addr, size)};
    }

    // Anything else needs translating, and translating a LOGICAL coordinate without the harvesting
    // the descriptor carries would be quietly wrong rather than merely unavailable.
    return {xy_pair(0, 0), att::resolve_core(*resolver, get_soc_descriptor(), core, addr, size)};
}

xy_pair TTDevice::resolve_coordinate(CoreCoord core, NocId noc) const {
    if (core.coord_system == CoordSystem::LITERAL) {
        return xy_pair(core.x, core.y);
    }
    if (!soc_descriptor_.has_value()) {
        UMD_THROW(error::UnresolvableCoordinateError, *this, core, noc);
    }
    return get_soc_descriptor().translate_chip_coord_to_translated(core, noc);
}

}  // namespace tt::umd
