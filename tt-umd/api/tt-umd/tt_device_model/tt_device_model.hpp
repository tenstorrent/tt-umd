// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

// Complete type, not a forward declaration: unique_ptr<IoWindow> is the public return type, so
// every implementer and caller needs the definition that instantiates its deleter.
#include "tt-umd/device_events/device_event_reader.hpp"
#include "tt-umd/io_window/io_window.hpp"
#include "tt-umd/topology/ip_block_layout.hpp"
#include "tt-umd/tt_device/protocol/device_protocol.hpp"
#include "tt-umd/types/io_window_config.hpp"

namespace tt::umd::att {
class EndpointResolver;
}

namespace tt::umd {
class DeviceFirmware;
class RiscReset;

class ArchitectureImplementation;
class DeviceLocks;
class DmaInterface;
class FirmwareInfoProvider;
class FirmwareTelemetryReader;
class HangDetector;
class JtagInterface;
class PcieInterface;
class PeerDmaInterface;
class RemoteInterface;
class SocArchDescriptor;
class SystemMemoryAllocator;

/**
 * Composition root for a single device's hardware-facing components.
 *
 * A model is built before the TTDevice that consumes it and handed over at construction, so
 * device-specific choices are made here rather than spread across TTDevice subclasses.
 *
 * Models are specialized by architecture, and by backend for simulation. The transport is
 * deliberately not a subclass axis: it selects a constructor instead, so one architecture model
 * serves every transport that architecture supports.
 *
 * This is a pure interface: it holds no state and provides no constructor, so each concrete model
 * declares whatever it needs to answer with. Required components are pure virtual; optional ones
 * return nullptr, and a concrete model overrides only those it actually provides.
 *
 * TODO: temporary note - components are declared here as they are decoupled from TTDevice, so only
 * some of the required ones appear so far. Remove this note once the migration is done.
 */
class TTDeviceModel {
public:
    virtual ~TTDeviceModel() = default;

    // Required components.
    virtual DeviceProtocol *get_device_protocol() = 0;

    /**
     * @brief The device's management firmware component.
     *
     * Created and owned by the concrete model, like every other component: the model knows its
     * architecture and backend statically, so no dispatch is involved in picking the implementation.
     */
    virtual DeviceFirmware *get_device_firmware() = 0;

    virtual ArchitectureImplementation *get_architecture_impl() = 0;

    // The model resolves this from what the caller supplied, or from its architecture's constants.
    virtual SocArchDescriptor *get_soc_arch_descriptor() = 0;

    // The allocator for host memory this device can reach; the buffers it produces carry this device's
    // communication id. Every model has to state its choice; null means the device cannot reach host memory.
    virtual SystemMemoryAllocator *get_system_memory_allocator() = 0;

    // Controls the reset state of the device's RISC cores. Every model has to state its choice;
    // null means the device has no RISC reset control.
    virtual RiscReset *get_risc_reset() = 0;

    // The locks that serialize work on this device across threads and processes. A remote device answers with
    // those of the local device it is reached through, since that is where its traffic contends.
    virtual DeviceLocks *get_device_locks() = 0;

    // Optional components.
    virtual HangDetector *get_hang_detector() { return nullptr; }

    // Lent from the firmware component, which owns them because they read state the firmware
    // publishes: null until DeviceFirmware::init_firmware() has run. Simulation models keep the
    // default - a simulated device has no firmware-published state to read.
    virtual FirmwareTelemetryReader *get_firmware_telemetry_reader() { return nullptr; }

    virtual FirmwareInfoProvider *get_firmware_info_provider() { return nullptr; }

    virtual PeerDmaInterface *get_peer_dma_interface() { return nullptr; }

    // A new reader on every call, since each reader keeps its own position in the device's records.
    // Null when the device or its driver does not deliver events.
    virtual std::unique_ptr<DeviceEventReader> create_event_reader() { return nullptr; }

    // Optional transport interfaces.
    virtual PcieInterface *get_pcie_interface() { return nullptr; }

    virtual DmaInterface *get_dma_interface() { return nullptr; }

    virtual JtagInterface *get_jtag_interface() { return nullptr; }

    virtual RemoteInterface *get_remote_interface() { return nullptr; }

    // Folds a target coordinate into the address, for an architecture whose NOC carries no
    // coordinate out of band. Null for every architecture that routes by coordinate, which is why
    // this is an optional component rather than a step in the I/O path: a model that returns null
    // is saying "my addresses already name their target", and TTDevice leaves them alone.
    virtual const att::EndpointResolver *get_endpoint_resolver() const { return nullptr; }

    /**
     * @brief Creates an I/O window mapping host memory to device address space.
     *
     * @param target Device-side target (core, address, NOC).
     * @param host Host-side properties (caching, size).
     * @param ordering Ordering of the window's transactions, for windows that can relax it.
     * @return Exclusively owned window handle, or nullptr when this device cannot map I/O windows.
     */
    virtual std::unique_ptr<IoWindow> create_io_window(
        TargetIoWindowConfig target, HostIoWindowConfig host, IoOrdering ordering) = 0;

    /**
     * @brief Answers TTDevice::get_access_points(). Empty by default.
     */
    virtual std::vector<AccessPointId> get_access_points() const { return {}; }

    /**
     * @brief Answers TTDevice::get_flat_address(), possibly from values known only at runtime.
     *
     * Reports no flat addresses by default.
     *
     * @param access_point One of get_access_points().
     * @param core Target core, in translated coordinates.
     * @param flags Transaction attributes, including direction, of the IoWindow the address is for.
     * @param ordering Transaction ordering mode of that IoWindow.
     * @param offset Byte offset in the core's memory.
     */
    virtual std::optional<uint64_t> get_flat_address(
        AccessPointId /*access_point*/,
        tt_xy_pair /*core*/,
        WindowFlags /*flags*/,
        IoOrdering /*ordering*/,
        uint64_t /*offset*/) const {
        return std::nullopt;
    }

    // Not in Base API spec 1.1.0. Lets a device with a controllable clock, simulated or emulated, make progress while
    // the host polls it. Silicon runs on its own, so the default does nothing.
    virtual void advance_device_execution() {}

    // TODO: temporary - SocDescriptor shares ownership of the architecture descriptor, so TTDevice
    // needs the shared_ptr rather than the raw pointer the Base API exposes above. Delete once
    // SocDescriptor's ownership model is revisited.
    virtual std::shared_ptr<SocArchDescriptor> get_shared_soc_arch_descriptor() = 0;
};

}  // namespace tt::umd
