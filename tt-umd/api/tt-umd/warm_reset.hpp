// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/utils/timeouts.hpp"

namespace tt::umd {

class WarmReset {
public:
    // noc_id is accepted for API stability but not honored yet: resets still use the thread's selected NOC.
    static bool warm_reset(
        std::vector<int> pci_device_ids = {},
        bool reset_m3 = false,
        bool secondary_bus_reset = true,
        std::chrono::milliseconds m3_delay = timeout::WARM_RESET_M3_TIMEOUT,
        NocId noc_id = NocId::DEFAULT_NOC);

    // Resets devices identified by their UMD chip IDs (indices into the list of device numbers as
    // returned by enumerate_tt_devices(), i.e. the N of the driver's character device).
    // These are equivalent to chip_id values from Cluster::get_target_mmio_device_ids().
    // This differs from warm_reset() which takes raw PCI device IDs directly.
    //
    // Device selection, shared with warm_reset_pci_bdfs(): an empty list resets every device. Entries that name no
    // device (a negative or out-of-range chip ID, a BDF no device has) are skipped. A non-empty list in which no entry
    // names a device resets nothing and returns false.
    static bool warm_reset_chip_id(
        const std::vector<int>& chip_ids = {},
        bool reset_m3 = false,
        bool secondary_bus_reset = true,
        std::chrono::milliseconds m3_delay = timeout::WARM_RESET_M3_TIMEOUT,
        NocId noc_id = NocId::DEFAULT_NOC);

    // Resets devices identified by their PCI BDF, written as lowercase hex "domain:bus:device.function" (e.g.
    // "0000:01:00.0"), selected as warm_reset_chip_id() describes.
    static bool warm_reset_pci_bdfs(
        const std::vector<std::string>& pci_bdfs = {},
        bool reset_m3 = false,
        bool secondary_bus_reset = true,
        std::chrono::milliseconds m3_delay = timeout::WARM_RESET_M3_TIMEOUT,
        NocId noc_id = NocId::DEFAULT_NOC);

    static bool ubb_warm_reset(const std::chrono::milliseconds timeout_ms = timeout::UBB_WARM_RESET_TIMEOUT);

    // Power-cycles devices by removing them from the PCIe bus and triggering a rescan.
    // Requires CAP_SYS_ADMIN (root).  Returns false if unsupported or permission is denied.
    static bool warm_reset_sysfs(std::vector<int> pci_device_ids = {});

private:
    static constexpr auto POST_RESET_WAIT = std::chrono::milliseconds(2'000);

    static bool warm_reset_blackhole_legacy(std::vector<int> pci_device_ids);

    static bool warm_reset_wormhole_legacy(std::vector<int> pci_device_ids, bool reset_m3);

    static bool warm_reset_arch_agnostic(
        std::vector<int> pci_device_ids,
        bool reset_m3,
        std::chrono::milliseconds reset_m3_timeout = timeout::WARM_RESET_M3_TIMEOUT,
        bool secondary_bus_reset = true);

    static bool galaxy_ubb_ipmi_reset(int ubb_num, int dev_num, int op_mode, int reset_time);

    // Resets all devices over IPMI and waits for them to come back, resetting the PCIe link first if reset_pcie_link
    // is set. Returns false if the reset command fails or a device does not reappear.
    static bool ubb_ipmi_reset_and_wait_for_devices(std::chrono::milliseconds timeout_ms, bool reset_pcie_link);
};

/**
 * Handles the Inter-Process Communication (IPC) for Warm Reset synchronization.
 *
 * This system uses Unix Domain Sockets to coordinate a "Reset" event across multiple
 * independent processes attached to the cluster.
 *
 * Architecture:
 * - The scope is currently system-wide (Cluster level), not per-device.
 * - Notifier (Writer): The process performing the reset notification.
 * It scans the listener directory and sends a notification to all connected sockets.
 * - Monitor (Listener): Any process that needs to prepare for a reset.
 * It creates a named socket in the listener directory and waits for notifications.
 */

class WarmResetCommunication {
public:
    enum class MessageType : uint8_t { PreReset = 0x01, PostReset = 0x02 };

    static constexpr MessageType PRE_RESET = MessageType::PreReset;
    static constexpr MessageType POST_RESET = MessageType::PostReset;
    static constexpr auto LISTENER_DIR = "/tmp/tt_umd_listeners";

    struct Monitor {
        static bool start_monitoring(
            std::function<void()>&& on_cleanup_request, std::function<void()>&& post_cleanup_request);

        static void stop_monitoring();
    };

    struct Notifier {
    public:
        static void notify_all_listeners_pre_reset(std::chrono::milliseconds timeout_ms);
        static void notify_all_listeners_post_reset();

    private:
        static void notify_all_listeners(MessageType msg_type, std::optional<std::chrono::milliseconds> timeout_ms);
    };
};

}  // namespace tt::umd
