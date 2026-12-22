// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <memory>
#include <optional>

#include "system_memory/simulation_sysmem_manager.hpp"
#include "tt-umd/tt_device_model/tt_device_model.hpp"
#include "tt_device/firmware/sw_emule_device_firmware.hpp"
#include "tt_device/locks/simulation_device_locks.hpp"
#include "tt_device/protocol/sw_emule_protocol.hpp"
#include "tt_device/reset/sw_emule_risc_reset.hpp"
#include "tt_device/sw_emule_device_memory.hpp"

namespace tt::umd {

class SocDescriptor;

// Model for a chip tt-emule emulates in this process. It owns the emulated memory, which the protocol and the IO
// windows reach directly, and host memory laid out as a simulated device's. Built only from sources every UMD build
// has, so an emule build does not need TT_UMD_BUILD_SIMULATION.
class SWEmuleTTDeviceModel final : public TTDeviceModel {
public:
    SWEmuleTTDeviceModel(
        const SocDescriptor& soc_descriptor, std::optional<uint64_t> chip_uid, uint32_t num_host_mem_channels);
    ~SWEmuleTTDeviceModel() override;

    DeviceProtocol* get_device_protocol() override { return &protocol_; }

    DeviceFirmware* get_device_firmware() override { return &device_firmware_; }

    ArchitectureImplementation* get_architecture_impl() override { return architecture_impl_.get(); }

    SocArchDescriptor* get_soc_arch_descriptor() override { return soc_arch_descriptor_.get(); }

    std::shared_ptr<SocArchDescriptor> get_shared_soc_arch_descriptor() override { return soc_arch_descriptor_; }

    SimulationSysmemManager* get_system_memory_allocator() override { return sysmem_manager_.get(); }

    RiscReset* get_risc_reset() override { return &risc_reset_; }

    DeviceLocks* get_device_locks() override { return &device_locks_; }

    std::unique_ptr<IoWindow> create_io_window(
        TargetIoWindowConfig target, HostIoWindowConfig host, IoOrdering ordering) override;

    // A host polling the device lets the emulated chip run, as a simulator's clock does.
    void advance_device_execution() override;

    SWEmuleDeviceMemory& get_memory() { return memory_; }

private:
    // Declared before the protocol, which refers to it.
    SWEmuleDeviceMemory memory_;
    SWEmuleProtocol protocol_;
    SimulationDeviceLocks device_locks_{&protocol_};
    SWEmuleDeviceFirmware device_firmware_;
    SWEmuleRiscReset risc_reset_;
    std::unique_ptr<ArchitectureImplementation> architecture_impl_;
    std::shared_ptr<SocArchDescriptor> soc_arch_descriptor_;
    std::unique_ptr<SimulationSysmemManager> sysmem_manager_;
};

}  // namespace tt::umd
