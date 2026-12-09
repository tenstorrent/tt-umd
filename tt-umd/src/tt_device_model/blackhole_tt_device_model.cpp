// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device_model/blackhole_tt_device_model.hpp"

#include <utility>

#include "device_events/kmd_device_event_reader.hpp"
#include "tt-umd/arch/blackhole_implementation.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/pcie/silicon_tlb_window.hpp"
#include "tt-umd/system_memory/silicon_sysmem_manager.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt_device/firmware/blackhole_device_firmware.hpp"
#include "tt_device/hang_detection/blackhole_hang_detector.hpp"
#include "tt_device/locks/kmd_device_locks.hpp"
#include "tt_device/protocol/io_window_factory.hpp"
#include "tt_device/protocol/pcie_protocol.hpp"
#include "tt_device/reset/classic_tile_risc_reset.hpp"
#include "tt_device_model/soc_arch_descriptor_resolver.hpp"

namespace tt::umd {

BlackholeTTDeviceModel::BlackholeTTDeviceModel(
    std::unique_ptr<PCIDevice> pci_device,
    bool use_safe_api,
    const std::shared_ptr<SocArchDescriptor> &soc_arch_descriptor) :
    soc_arch_descriptor_(resolve_soc_arch_descriptor<tt::ARCH::BLACKHOLE>(soc_arch_descriptor)),
    architecture_impl_(std::make_unique<BlackholeImplementation>()),
    device_locks_(std::make_unique<KmdDeviceLocks>(pci_device->get_device_num())) {
    // The protocol takes ownership of the device; the system memory allocator pins through it.
    PCIDevice *pinning_device = pci_device.get();
    pci_device_num_ = pci_device->get_device_num();
    // The protocol's timeout check looks the detector up only when an op overruns. Until it exists, an
    // overrun is not judged a hang, as when no check is wired.
    auto pcie_protocol = std::make_unique<PcieProtocol>(
        std::move(pci_device), device_locks_.get(), use_safe_api, [this](NocId noc) -> bool {
            return hang_detector_ != nullptr && hang_detector_->is_noc_hung(noc).value_or(false);
        });
    PcieProtocol *pcie = pcie_protocol.get();
    pcie_interface_ = pcie;
    dma_interface_ = pcie;
    io_window_factory_ = pcie;
    peer_dma_interface_ = pcie;
    protocol_ = std::move(pcie_protocol);
    system_memory_allocator_ = std::make_unique<SiliconSysmemManager>(pinning_device, protocol_->get_mmio_id());
    if (use_safe_api) {
        SiliconTlbWindow::set_sigbus_safe_handler(true);
    }

    risc_reset_ = std::make_unique<ClassicTileRiscReset>(protocol_.get(), architecture_impl_.get());
    device_firmware_ = std::make_unique<BlackholeDeviceFirmware>(
        protocol_.get(), pcie_interface_, jtag_interface_, architecture_impl_.get(), device_locks_.get());
    // The detector probes through a reader the protocol builds, and picks the core it probes from the NOC
    // translation state the firmware reads, so it comes after both.
    hang_detector_ = std::make_unique<BlackholeHangDetector>(
        protocol_.get(), pcie->make_noc_probe_reader(), device_firmware_->get_noc_translation_enabled());
}

// Out-of-line: the unique_ptr members hold forward-declared types, whose deleters need a
// complete type where the destructor is instantiated.
BlackholeTTDeviceModel::~BlackholeTTDeviceModel() = default;

std::unique_ptr<IoWindow> BlackholeTTDeviceModel::create_io_window(
    TargetIoWindowConfig target, HostIoWindowConfig host, IoOrdering ordering) {
    // Over a remote link there is no BAR to map, so the window is left to TTDevice.
    return io_window_factory_ == nullptr ? nullptr : io_window_factory_->create_io_window(target, host, ordering);
}

DeviceProtocol *BlackholeTTDeviceModel::get_device_protocol() { return protocol_.get(); }

DeviceFirmware *BlackholeTTDeviceModel::get_device_firmware() { return device_firmware_.get(); }

RiscReset *BlackholeTTDeviceModel::get_risc_reset() { return risc_reset_.get(); }

DeviceLocks *BlackholeTTDeviceModel::get_device_locks() { return device_locks_.get(); }

FirmwareTelemetryReader *BlackholeTTDeviceModel::get_firmware_telemetry_reader() {
    return device_firmware_->get_firmware_telemetry_reader();
}

FirmwareInfoProvider *BlackholeTTDeviceModel::get_firmware_info_provider() {
    return device_firmware_->get_firmware_info_provider();
}

SocArchDescriptor *BlackholeTTDeviceModel::get_soc_arch_descriptor() { return soc_arch_descriptor_.get(); }

ArchitectureImplementation *BlackholeTTDeviceModel::get_architecture_impl() { return architecture_impl_.get(); }

std::shared_ptr<SocArchDescriptor> BlackholeTTDeviceModel::get_shared_soc_arch_descriptor() {
    return soc_arch_descriptor_;
}

HangDetector *BlackholeTTDeviceModel::get_hang_detector() { return hang_detector_.get(); }

PcieInterface *BlackholeTTDeviceModel::get_pcie_interface() { return pcie_interface_; }

DmaInterface *BlackholeTTDeviceModel::get_dma_interface() { return dma_interface_; }

PeerDmaInterface *BlackholeTTDeviceModel::get_peer_dma_interface() { return peer_dma_interface_; }

JtagInterface *BlackholeTTDeviceModel::get_jtag_interface() { return jtag_interface_; }

RemoteInterface *BlackholeTTDeviceModel::get_remote_interface() { return remote_interface_; }

SystemMemoryAllocator *BlackholeTTDeviceModel::get_system_memory_allocator() { return system_memory_allocator_.get(); }

std::unique_ptr<DeviceEventReader> BlackholeTTDeviceModel::create_event_reader() {
    if (!PCIDevice::is_device_events_supported()) {
        return nullptr;
    }
    return std::make_unique<KmdDeviceEventReader>(pci_device_num_);
}

}  // namespace tt::umd
