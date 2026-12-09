// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <memory>

#include "tt-umd/tt_device_model/tt_device_model.hpp"

namespace tt::umd {
class BlackholeDeviceFirmware;
class ClassicTileRiscReset;

class ArchitectureImplementation;
class HangDetector;
class IoWindowFactory;
class KmdDeviceLocks;
class PCIDevice;
class SocArchDescriptor;
class SystemMemoryAllocator;
class RemoteCommunication;

// Model for a Blackhole device, over any transport that reaches one. Each constructor builds the
// protocol for its transport and, knowing the concrete protocol type, records the interfaces that
// protocol provides -- the rest stay null.
class BlackholeTTDeviceModel : public TTDeviceModel {
public:
    BlackholeTTDeviceModel(
        std::unique_ptr<PCIDevice> pci_device,
        bool use_safe_api,
        const std::shared_ptr<SocArchDescriptor> &soc_arch_descriptor);

    ~BlackholeTTDeviceModel() override;

    std::unique_ptr<IoWindow> create_io_window(
        TargetIoWindowConfig target, HostIoWindowConfig host, IoOrdering ordering) override;

    DeviceProtocol *get_device_protocol() override;

    DeviceFirmware *get_device_firmware() override;

    RiscReset *get_risc_reset() override;

    DeviceLocks *get_device_locks() override;

    FirmwareTelemetryReader *get_firmware_telemetry_reader() override;

    FirmwareInfoProvider *get_firmware_info_provider() override;

    std::unique_ptr<DeviceEventReader> create_event_reader() override;

    ArchitectureImplementation *get_architecture_impl() override;

    HangDetector *get_hang_detector() override;

    SocArchDescriptor *get_soc_arch_descriptor() override;

    PcieInterface *get_pcie_interface() override;

    DmaInterface *get_dma_interface() override;

    PeerDmaInterface *get_peer_dma_interface() override;

    JtagInterface *get_jtag_interface() override;

    RemoteInterface *get_remote_interface() override;

    std::shared_ptr<SocArchDescriptor> get_shared_soc_arch_descriptor() override;

    SystemMemoryAllocator *get_system_memory_allocator() override;

private:
    std::shared_ptr<SocArchDescriptor> soc_arch_descriptor_;
    std::unique_ptr<ArchitectureImplementation> architecture_impl_;
    // Declared before the protocol, which borrows them.
    std::unique_ptr<KmdDeviceLocks> device_locks_;

    std::unique_ptr<DeviceProtocol> protocol_;
    PcieInterface *pcie_interface_ = nullptr;
    DmaInterface *dma_interface_ = nullptr;
    IoWindowFactory *io_window_factory_ = nullptr;
    PeerDmaInterface *peer_dma_interface_ = nullptr;
    JtagInterface *jtag_interface_ = nullptr;
    RemoteInterface *remote_interface_ = nullptr;
    // The /dev/tenstorrent number the device was opened with; each event reader opens its own handle to it.
    int pci_device_num_ = -1;

    // Must come after protocol_: the detector holds the protocol's NOC probe window, which needs the
    // protocol's PCIDevice alive when it is released.
    std::unique_ptr<HangDetector> hang_detector_;

    // Declared after the transports and the locks: it borrows them, so it must be destroyed first.
    std::unique_ptr<BlackholeDeviceFirmware> device_firmware_;

    // Borrows the protocol and the architecture implementation, so it is declared after them.
    std::unique_ptr<ClassicTileRiscReset> risc_reset_;

    // Pins through the protocol's PCIDevice, so it is declared after the protocol and destroyed first.
    std::unique_ptr<SystemMemoryAllocator> system_memory_allocator_;
};

}  // namespace tt::umd
