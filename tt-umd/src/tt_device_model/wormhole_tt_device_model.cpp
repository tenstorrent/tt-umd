// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device_model/wormhole_tt_device_model.hpp"

#include <utility>

#include "tt-umd/arch/wormhole_implementation.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/pcie/silicon_tlb_window.hpp"
#include "tt-umd/system_memory/silicon_sysmem_manager.hpp"
#include "tt-umd/tt_device/remote_communication.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt_device/firmware/wormhole_device_firmware.hpp"
#include "tt_device/hang_detection/wormhole_hang_detector.hpp"
#include "tt_device/locks/kmd_device_locks.hpp"
#include "tt_device/protocol/io_window_factory.hpp"
#include "tt_device/protocol/pcie_protocol.hpp"
#include "tt_device/protocol/remote_protocol.hpp"
#include "tt_device/reset/classic_tile_risc_reset.hpp"
#include "tt_device_model/soc_arch_descriptor_resolver.hpp"

namespace tt::umd {

WormholeTTDeviceModel::WormholeTTDeviceModel(
    std::unique_ptr<PCIDevice> pci_device,
    bool use_safe_api,
    const std::shared_ptr<SocArchDescriptor> &soc_arch_descriptor) :
    soc_arch_descriptor_(resolve_soc_arch_descriptor<tt::ARCH::WORMHOLE_B0>(soc_arch_descriptor)),
    architecture_impl_(std::make_unique<WormholeImplementation>()),
    kmd_device_locks_(std::make_unique<KmdDeviceLocks>(pci_device->get_device_num())),
    device_locks_(kmd_device_locks_.get()) {
    // The protocol takes ownership of the device; the system memory allocator pins through it.
    PCIDevice *pinning_device = pci_device.get();
    // The detector probes through a reader the protocol builds, so it comes after the protocol, and the
    // protocol's timeout check looks it up only when an op overruns. Until it exists, an overrun is not
    // judged a hang, as when no check is wired.
    auto pcie_protocol =
        std::make_unique<PcieProtocol>(std::move(pci_device), device_locks_, use_safe_api, [this](NocId noc) -> bool {
            return hang_detector_ != nullptr && hang_detector_->is_noc_hung(noc).value_or(false);
        });
    hang_detector_ =
        std::make_unique<WormholeHangDetector>(pcie_protocol.get(), pcie_protocol->make_noc_probe_reader());
    pcie_interface_ = pcie_protocol.get();
    dma_interface_ = pcie_protocol.get();
    io_window_factory_ = pcie_protocol.get();
    peer_dma_interface_ = pcie_protocol.get();
    protocol_ = std::move(pcie_protocol);
    system_memory_allocator_ = std::make_unique<SiliconSysmemManager>(pinning_device, protocol_->get_mmio_id());
    if (use_safe_api) {
        SiliconTlbWindow::set_sigbus_safe_handler(true);
    }

    risc_reset_ = std::make_unique<ClassicTileRiscReset>(protocol_.get(), architecture_impl_.get());
    device_firmware_ = std::make_unique<WormholeDeviceFirmware>(
        protocol_.get(), pcie_interface_, jtag_interface_, remote_interface_, architecture_impl_.get(), device_locks_);
}

WormholeTTDeviceModel::WormholeTTDeviceModel(
    std::unique_ptr<RemoteCommunication> remote_communication,
    const std::shared_ptr<SocArchDescriptor> &soc_arch_descriptor) :
    soc_arch_descriptor_(resolve_soc_arch_descriptor<tt::ARCH::WORMHOLE_B0>(soc_arch_descriptor)),
    architecture_impl_(std::make_unique<WormholeImplementation>()),
    device_locks_(remote_communication->get_local_device()->get_device_locks()) {
    auto remote_protocol = std::make_unique<RemoteProtocol>(std::move(remote_communication));
    remote_interface_ = remote_protocol.get();
    protocol_ = std::move(remote_protocol);
    // Reads through the local protocol: nothing consults this detector from inside a timed-out op.
    hang_detector_ = std::make_unique<WormholeHangDetector>(
        remote_interface_->get_remote_communication()->get_local_device()->get_device_protocol(),
        /*noc_reg_reader=*/NocRegReader{});

    risc_reset_ = std::make_unique<ClassicTileRiscReset>(protocol_.get(), architecture_impl_.get());
    device_firmware_ = std::make_unique<WormholeDeviceFirmware>(
        protocol_.get(), pcie_interface_, jtag_interface_, remote_interface_, architecture_impl_.get(), device_locks_);
}

// Out-of-line: the unique_ptr members hold forward-declared types, whose deleters need a
// complete type where the destructor is instantiated.
WormholeTTDeviceModel::~WormholeTTDeviceModel() = default;

std::unique_ptr<IoWindow> WormholeTTDeviceModel::create_io_window(
    TargetIoWindowConfig target, HostIoWindowConfig host, IoOrdering ordering) {
    // Over a remote link there is no BAR to map, so the window is left to TTDevice.
    return io_window_factory_ == nullptr ? nullptr : io_window_factory_->create_io_window(target, host, ordering);
}

DeviceProtocol *WormholeTTDeviceModel::get_device_protocol() { return protocol_.get(); }

DeviceFirmware *WormholeTTDeviceModel::get_device_firmware() { return device_firmware_.get(); }

RiscReset *WormholeTTDeviceModel::get_risc_reset() { return risc_reset_.get(); }

DeviceLocks *WormholeTTDeviceModel::get_device_locks() { return device_locks_; }

FirmwareTelemetryReader *WormholeTTDeviceModel::get_firmware_telemetry_reader() {
    return device_firmware_->get_firmware_telemetry_reader();
}

FirmwareInfoProvider *WormholeTTDeviceModel::get_firmware_info_provider() {
    return device_firmware_->get_firmware_info_provider();
}

SocArchDescriptor *WormholeTTDeviceModel::get_soc_arch_descriptor() { return soc_arch_descriptor_.get(); }

ArchitectureImplementation *WormholeTTDeviceModel::get_architecture_impl() { return architecture_impl_.get(); }

std::shared_ptr<SocArchDescriptor> WormholeTTDeviceModel::get_shared_soc_arch_descriptor() {
    return soc_arch_descriptor_;
}

HangDetector *WormholeTTDeviceModel::get_hang_detector() { return hang_detector_.get(); }

PcieInterface *WormholeTTDeviceModel::get_pcie_interface() { return pcie_interface_; }

DmaInterface *WormholeTTDeviceModel::get_dma_interface() { return dma_interface_; }

PeerDmaInterface *WormholeTTDeviceModel::get_peer_dma_interface() { return peer_dma_interface_; }

JtagInterface *WormholeTTDeviceModel::get_jtag_interface() { return jtag_interface_; }

RemoteInterface *WormholeTTDeviceModel::get_remote_interface() { return remote_interface_; }

SystemMemoryAllocator *WormholeTTDeviceModel::get_system_memory_allocator() { return system_memory_allocator_.get(); }

}  // namespace tt::umd
