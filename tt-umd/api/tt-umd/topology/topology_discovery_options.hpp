// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "tt-umd/types/communication_protocol.hpp"
#include "tt-umd/types/noc_id.hpp"

namespace tt::umd {
/**
 * @brief Settings for discovering the chips a simulator models, rather than the host's own.
 *
 * A simulation backend has no OS device enumeration, so the image is asked which endpoints it
 * exposes and a device is created for each. io_device_type stays PCIe: a simulator models PCIe.
 */
struct SimulationDiscoveryOptions {
    /**
     * @brief Path to the simulator (a libttsim .so) whose chips discovery should walk.
     */
    std::string simulator_path;

    /**
     * @brief Number of host memory channels to give each simulated device.
     */
    int num_host_mem_channels = 0;
};

/**
 * @brief JTAG2AXI bridge generation an OpenOCD endpoint drives.
 */
enum class Jtag2AxiVersion { V1, V2 };

/**
 * @brief Settings for reaching one package through a register endpoint instead of a host bus: the
 * emulator AXI command server (IODeviceType::AXI) or an OpenOCD JTAG2AXI endpoint (IODeviceType::JTAG).
 */
struct EndpointDiscoveryOptions {
    /**
     * @brief Host name or address of the endpoint.
     */
    std::string host;

    /**
     * @brief TCP port of the endpoint.
     */
    uint16_t port = 0;

    /**
     * @brief JTAG2AXI bridge generation. Read for JTAG only.
     */
    Jtag2AxiVersion jtag2axi_version = Jtag2AxiVersion::V2;

    /**
     * @brief AXI only. false sends INIT once, which is a full model reset on the emulator server and
     * drops any bring-up an earlier client performed.
     */
    bool skip_init = true;

    /**
     * @brief JTAG only: position of each chiplet bus's TAP in the scan chain OpenOCD drives, one per
     * bus in the package's bus order. Empty is accepted for a one-bus package and means position 0.
     * The positions belong to the session and probe setup, so they are not in the SoC descriptor.
     */
    std::vector<uint32_t> chain_positions;
};

/**
 * @brief Configuration options for controlling the behavior of the topology discovery process.
 *
 * This struct allows customization of how the UMD handles various scenarios
 * and potential issues encountered while discovering the hardware topology,
 * such as firmware mismatches or link training status.
 * The default initializers for these options match the expectations of tt-metal,
 * which requires strict checks and failing fast when a problem is discovered.
 */
struct TopologyDiscoveryOptions {
    /**
     * @brief Defines actions to take for selected issues during topology discovery.
     */
    enum class Action {
        THROW,   ///< Throw an exception and halt the discovery process.
        IGNORE,  ///< Log a warning message and continue the discovery process.
    };

    /**
     * @brief Action to take when a device's chip management firmware (CMFW) version does not match the expected
     * version. Defaults to THROW.
     */
    Action cmfw_mismatch_action = Action::THROW;

    /**
     * @brief Action to take when a device's chip management firmware (CMFW) version is unsupported by UMD.
     * Defaults to THROW.
     */
    Action cmfw_unsupported_action = Action::THROW;

    /**
     * @brief Action to take when the Ethernet firmware (ETH FW) version does not match the expected version across
     * devices. Defaults to THROW.
     */
    Action eth_fw_mismatch_action = Action::THROW;

    /**
     * @brief Action to take when an unexpected routing firmware configuration is detected.
     * Defaults to THROW.
     */
    Action unexpected_routing_firmware_config = Action::THROW;

    /**
     * @brief Action to take when Ethernet firmware heartbeat check fails.
     * The Ethernet firmware check is done on every ETH core on a device.
     * This means that Ethernet firmware on a particular core has crashed and cannot serve I/O.
     * If set to IGNORE, discovery from this core is skipped as it is certain not to be possible.
     * Defaults to THROW.
     */
    Action eth_fw_heartbeat_failure = Action::THROW;

    /**
     * @brief Action to take when device initialization fails. IGNORE keeps devices it can
     * and marks them as unhealthy.
     * Defaults to THROW.
     */
    Action device_init_failure_action = Action::THROW;

    /**
     * @brief If true, the discovery process will attempt to find and include remote devices connected via Ethernet.
     * If false, only locally connected devices will be discovered.
     * Defaults to true.
     */
    bool discover_remote_devices = true;

    /**
     * @brief If true, the driver will wait for Ethernet link training to complete before proceeding.
     * This ensures that Ethernet links are fully operational, but can potentially slow down discovery.
     * Defaults to true.
     */
    bool wait_on_ethernet_link_training = true;

    /**
     * @brief If true, enables Ethernet link retraining on 6U machines when training fails.
     * When enabled, failed Ethernet links will be retrained up to a configured number of attempts.
     * Defaults to false.
     */
    bool perform_6u_eth_retrain = false;

    // Leave discovered devices in low-power mode. Blackhole devices are always opened power aware
    // (O_APPEND, KMD >= 2.6.0); unless this is set, discovery requests BUSY on each local device.
    // When true, Tensix may be clock gated and must not be accessed until set_power_state(BUSY).
    bool low_power = false;

    /**
     * @brief If true, TTDevice instances created during discovery will use the safe API
     * (forwarded as the use_safe_api argument to create_tt_device).
     * Defaults to false.
     */
    bool use_safe_api = false;

    /**
     * @brief Transport type used to reach local devices during discovery.
     * Defaults to PCIe. AXI and JTAG reach a register endpoint and need `endpoint`.
     */
    IODeviceType io_device_type = IODeviceType::PCIe;

    /**
     * @brief Path to a custom SoC descriptor YAML file. If empty, the descriptor
     * is auto-detected from the hardware.
     */
    std::string soc_descriptor_path;

    /**
     * @brief Cluster id to stamp on the discovered cluster descriptor: a unique string identifying
     * the group of Tenstorrent accelerators attached to a common host / controller / root complex.
     * Defaults to the OS hostname, which is the right answer on bare metal. Callers running in a
     * container or a VM, where gethostname() names the container or the guest rather than the
     * accelerator group, have to supply one.
     *
     * Discovery throws when the supplied id is empty, longer than 128 characters, or contains
     * anything outside [A-Za-z0-9._-].
     */
    std::optional<std::string> cluster_id;

    /**
     * @brief Set to discover a simulator's chips instead of the host's; leave unset for silicon.
     *
     * The option's presence is the choice of backend, so a simulator can never be selected without
     * the settings it needs, nor those settings supplied for a host that will not read them.
     */
    std::optional<SimulationDiscoveryOptions> simulation;

    /**
     * @brief Set to open one package at a register endpoint; leave unset for a host bus or a simulator.
     *
     * Its presence is the choice of backend, as for `simulation`. It needs io_device_type AXI or JTAG
     * and a soc_descriptor_path, since an endpoint has no bus to probe an architecture from, and it
     * excludes `simulation` and use_safe_api.
     */
    std::optional<EndpointDiscoveryOptions> endpoint;

    /**
     * @brief NOC to use during device discovery.
     */
    NocId noc = NocId::DEFAULT_NOC;
};
}  // namespace tt::umd
