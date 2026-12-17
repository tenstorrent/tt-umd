// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <memory>
#include <vector>

#include "tt-umd/pcie/pcie_device_info.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/communication_protocol.hpp"

namespace tt::umd {

struct EndpointDiscoveryOptions;
class RemoteCommunication;
class SocArchDescriptor;
class SocDescriptor;
class TTDevice;

/**
 * @brief Lists the locally attached devices reachable over a transport.
 *
 * Initializes no device and maps no device memory, so it is cheap and safe to call before any device exists.
 *
 * @param device_type Transport to look for devices on.
 * @return Device numbers, each one accepted by create_tt_device() with the same device_type.
 */
std::vector<int> enumerate_tt_devices(IODeviceType device_type = IODeviceType::PCIe);

/**
 * @brief Reports the architecture of a locally attached device without initializing it.
 *
 * Maps no device memory and talks to no firmware, so it is cheap and safe to call before any
 * device exists.
 *
 * @param device_number A device number from enumerate_tt_devices() with the same device_type.
 * @param device_type Transport the device is reached over.
 */
tt::ARCH get_tt_device_arch(int device_number, IODeviceType device_type = IODeviceType::PCIe);

/**
 * @brief Creates a TTDevice for a locally attached device.
 *
 * Probes the architecture over the requested transport, builds the model for it, and hands that
 * model to the device.
 *
 * @param device_number A device number from enumerate_tt_devices().
 * @param device_type Transport to reach the device over.
 * @param use_safe_api Enables the I/O API that recovers from SIGBUS. PCIe only.
 * @param soc_arch_descriptor Architecture descriptor to build with; the architecture's own is used
 * when none is given.
 */
std::unique_ptr<TTDevice> create_tt_device(
    int device_number,
    IODeviceType device_type = IODeviceType::PCIe,
    bool use_safe_api = false,
    const std::shared_ptr<SocArchDescriptor>& soc_arch_descriptor = nullptr);

/**
 * @brief Creates a TTDevice for one Grendel chiplet package reached through a register endpoint.
 *
 * Attaches to the endpoint; the model behind it is not brought up, reset or shut down, unless the
 * options ask the emulator AXI command server for INIT.
 *
 * @param transport IODeviceType::AXI (the emulator AXI command server) or IODeviceType::JTAG (an
 * OpenOCD JTAG2AXI endpoint).
 * @param endpoint Where the endpoint is and how to attach to it.
 * @param soc_arch_descriptor The package's descriptor: architecture QUASAR, with a `package`. Required,
 * since an endpoint has no bus to probe an architecture from.
 * @throws error::RuntimeError naming TT_UMD_BUILD_GRENDEL_JTAG in a build without that option, before
 * anything else is checked; otherwise for a transport other than AXI or JTAG, a null descriptor, a
 * descriptor of another architecture or without `package`, options that do not fit the transport and
 * the package, and an endpoint that cannot be opened.
 */
std::unique_ptr<TTDevice> create_tt_device(
    IODeviceType transport,
    const EndpointDiscoveryOptions& endpoint,
    const std::shared_ptr<SocArchDescriptor>& soc_arch_descriptor);

/**
 * @brief PCIe identity and placement of a locally attached device, read without opening it.
 *
 * Reports the same data as the opened device's PcieInterface::get_device_info(). Throws if no
 * device with that number is attached.
 *
 * @param device_number A device number from enumerate_tt_devices(IODeviceType::PCIe).
 */
PcieDeviceInfo get_tt_device_pcie_info(int device_number);

/**
 * @brief Creates a TTDevice for a device reached over ethernet through a local one.
 *
 * @param remote_communication Communication with the remote device, through its gateway.
 * @param soc_arch_descriptor Architecture descriptor to build with; the architecture's own is used
 * when none is given.
 */
std::unique_ptr<TTDevice> create_tt_device(
    std::unique_ptr<RemoteCommunication> remote_communication,
    const std::shared_ptr<SocArchDescriptor>& soc_arch_descriptor = nullptr);

#ifdef TT_UMD_BUILD_SIMULATION
/**
 * @brief Creates a TTDevice for a simulated remote device, which supplies its own SoC descriptor.
 *
 * A remote device is normally initialized over ARC, which builds its SocDescriptor. A simulated
 * remote chip has no ARC to probe, so the caller supplies the descriptor.
 *
 * @param remote_communication Communication with the simulated remote device.
 * @param soc_descriptor The descriptor the device is built with; its architecture must match the
 * remote device's.
 *
 * TODO: temporary - remove once ttsim provides a mocked ARC that can serve the SocDescriptor like
 * silicon does.
 */
std::unique_ptr<TTDevice> create_simulation_remote_tt_device(
    std::unique_ptr<RemoteCommunication> remote_communication, const SocDescriptor& soc_descriptor);
#endif  // TT_UMD_BUILD_SIMULATION

}  // namespace tt::umd
