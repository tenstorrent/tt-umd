// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <functional>
#include <memory>

#include "system_memory/simulation_sysmem_manager.hpp"
#include "tt-umd/tt_device_model/tt_device_model.hpp"
#include "tt-umd/types/arch.hpp"

namespace tt::umd {

class RiscReset;
class RtlSimProtocol;
class SimulationProtocol;
class SocDescriptor;
class TTSimProtocol;

// Model for a simulated device. A simulation backend is reached in-process rather than over a host
// transport, and takes its architecture from the SoC descriptor it is built with rather than from a
// probed device.
// TODO: split into one model per backend (RTL simulation, TTSim) once they wire components that
// actually differ between them.
class SimulationTTDeviceModel : public TTDeviceModel {
public:
    // A TTSim chip over protocol, which this brings up. The architecture descriptor is resolved from, in order: one
    // supplied by the caller, the simulator's own SoC descriptor YAML, then the architecture's constants. Resolving it
    // here is what stops construct_soc_descriptor() rebuilding it from architecture defaults instead.
    // sysmem_manager is null for a client-mode device: its host memory lives in the remote host's process.
    SimulationTTDeviceModel(
        std::unique_ptr<TTSimProtocol> protocol,
        const SocDescriptor &soc_descriptor,
        std::unique_ptr<SimulationSysmemManager> sysmem_manager);

    // For a TTSim chip whose SoC descriptor is built only once it can be read, so there is none to take
    // the architecture from yet. The architecture descriptor is the caller's, or the architecture's
    // constants when null.
    SimulationTTDeviceModel(
        std::unique_ptr<TTSimProtocol> protocol,
        tt::ARCH arch,
        std::unique_ptr<SimulationSysmemManager> sysmem_manager,
        const std::shared_ptr<SocArchDescriptor> &soc_arch_descriptor);

    // An RTL simulation chip over protocol, which this brings up. The architecture descriptor comes from the
    // simulator's own SoC descriptor YAML when it exists, and from the architecture's constants otherwise.
    // sysmem_manager is null for a client-mode device: its host memory lives in the remote host's process.
    SimulationTTDeviceModel(
        std::unique_ptr<RtlSimProtocol> protocol,
        const SocDescriptor &soc_descriptor,
        std::unique_ptr<SimulationSysmemManager> sysmem_manager);

    ~SimulationTTDeviceModel() override;

    // Windows sit over the simulator's TLBs, which the protocol allocates and drives.
    std::unique_ptr<IoWindow> create_io_window(
        TargetIoWindowConfig target, HostIoWindowConfig host, IoOrdering ordering) override;

    // A simulator's clock is driven from the host, so polling the device has to advance it.
    void advance_device_execution() override;

    DeviceProtocol *get_device_protocol() override;

    // Serving a PcieInterface obliges this: TTDevice runs its bus-hang check during startup
    // whenever one is present, and refuses to proceed without a detector to ask.
    HangDetector *get_hang_detector() override;

    DeviceFirmware *get_device_firmware() override;

    RiscReset *get_risc_reset() override;

    // Lent onward from the firmware, exactly as the silicon models do.
    FirmwareTelemetryReader *get_firmware_telemetry_reader() override;

    FirmwareInfoProvider *get_firmware_info_provider() override;

    ArchitectureImplementation *get_architecture_impl() override;

    SocArchDescriptor *get_soc_arch_descriptor() override;

    std::shared_ptr<SocArchDescriptor> get_shared_soc_arch_descriptor() override;

    // Typed, so the backend can wire the simulator's host-memory callbacks to the same manager.
    SimulationSysmemManager *get_system_memory_allocator() override;

    // Access points are where an RTL simulator's sockets enter the chip's NOC. TTSim has none.
    std::vector<AccessPointId> get_access_points() const override;

    std::optional<uint64_t> get_flat_address(
        AccessPointId access_point,
        tt_xy_pair core,
        WindowFlags flags,
        IoOrdering ordering,
        uint64_t offset) const override;

private:
    // Its precondition -- a protocol with a working transport -- is one only the protocol itself
    // can know it has met, so TTSimProtocol is the single caller rather than this being public with a
    // condition no one outside can check.
    friend class TTSimProtocol;

    // The components every simulated device has, whichever backend serves it.
    SimulationTTDeviceModel(
        tt::ARCH arch,
        std::unique_ptr<SimulationSysmemManager> sysmem_manager,
        const std::shared_ptr<SocArchDescriptor> &soc_arch_descriptor);

    // Replace the firmware that reports nothing with the architecture's own, which reads what the
    // simulator publishes through protocol. Called only once the protocol's transport works: an
    // architecture firmware reads the device in its constructor. A no-op for architectures that
    // publish no firmware state.
    void use_arch_device_firmware(TTSimProtocol &protocol);

    // Which architecture's firmware use_arch_device_firmware() installs.
    tt::ARCH arch_;
    std::shared_ptr<SocArchDescriptor> soc_arch_descriptor_;
    std::unique_ptr<ArchitectureImplementation> architecture_impl_;
    // Declared before the protocol: the simulator writes host memory through it until the protocol shuts it down.
    std::unique_ptr<SimulationSysmemManager> sysmem_manager_;
    std::unique_ptr<SimulationProtocol> protocol_;
    // protocol_, typed, for what only an RTL simulation answers. Null for TTSim.
    RtlSimProtocol *rtl_sim_protocol_ = nullptr;
    std::unique_ptr<HangDetector> hang_detector_;
    // Declared after the protocol, which they borrow, so they are destroyed first.
    std::unique_ptr<DeviceFirmware> device_firmware_;
    std::unique_ptr<RiscReset> risc_reset_;
    // The telemetry reader and info provider belong to the concrete architecture firmwares rather
    // than to the DeviceFirmware interface, and exist only once init_firmware has run, so they are
    // captured as lookups read at call time. Empty while the firmware reports nothing.
    std::function<FirmwareTelemetryReader *()> telemetry_reader_lookup_;
    std::function<FirmwareInfoProvider *()> info_provider_lookup_;
    // Served while no architecture firmware is installed: the provider is a component every device
    // serves, and a simulator that models no firmware answers every query with "unavailable".
    std::unique_ptr<FirmwareInfoProvider> unreported_firmware_info_;
};

}  // namespace tt::umd
