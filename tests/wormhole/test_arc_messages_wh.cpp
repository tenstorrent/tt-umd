// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "tests/test_utils/device_test_utils.hpp"
#include "tt-umd-workload/cluster.hpp"
#include "tt-umd/arch/architecture_implementation.hpp"
#include "tt-umd/arch/wormhole_implementation.hpp"
#include "tt-umd/cluster_descriptor.hpp"
#include "tt-umd/coordinates/coordinate_manager.hpp"
#include "tt-umd/tt_device/firmware/device_firmware.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/utils/timeouts.hpp"

using namespace tt::umd;

TEST(WormholeArcMessages, WormholeArcMessagesHarvesting) {
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    for (uint32_t chip_id : cluster->get_target_device_ids()) {
        TTDevice* tt_device = cluster->get_tt_device(chip_id);

        auto harvesting_mask_cluster_desc = cluster->get_cluster_description()->get_harvesting_masks(chip_id);

        DeviceCommandResult result = tt_device->get_device_firmware()->send_device_command(
            wormhole::ARC_MSG_COMMON_PREFIX | static_cast<uint32_t>(wormhole::arc_message_type::ARC_GET_HARVESTING),
            {0, 0},
            timeout::FIRMWARE_MESSAGE_TIMEOUT);

        EXPECT_EQ(result.exit_code, 0u);
        EXPECT_EQ(
            CoordinateManager::shuffle_tensix_harvesting_mask(tt::ARCH::WORMHOLE_B0, result.return_values.at(0)),
            harvesting_mask_cluster_desc.tensix_harvesting_mask);
    }
}

// Verifies the firmware info provider's telemetry-backed AICLK matches the value the GET_AICLK
// firmware command reports, at both settled clock states. This gates deleting the temporary
// Wormhole branch in TTDevice::get_clock(): the provider reads the smbus telemetry word, which the
// firmware publishes on a refresh interval, so each comparison polls the provider until it
// converges to the command's value or times out. If this fails, the provider needs per-arch
// handling for Wormhole instead.
TEST(WormholeArcMessages, WormholeFirmwareInfoProviderAiclkParity) {
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    for (uint32_t chip_id : cluster->get_target_device_ids()) {
        TTDevice* tt_device = cluster->get_tt_device(chip_id);

        auto read_aiclk_via_command = [&tt_device]() {
            DeviceCommandResult result = tt_device->get_device_firmware()->send_device_command(
                wormhole::ARC_MSG_COMMON_PREFIX | static_cast<uint32_t>(wormhole::arc_message_type::GET_AICLK),
                {0xFFFF, 0xFFFF},
                timeout::FIRMWARE_MESSAGE_TIMEOUT);
            EXPECT_EQ(result.exit_code, 0u);
            return result.return_values.at(0);
        };

        // BUSY last, so the device is left at full speed for whatever runs next.
        for (ClockState state : {ClockState::IDLE, ClockState::BUSY}) {
            // Drives AICLK through the firmware and waits for it to settle near the target.
            tt_device->set_clock_state(state);

            const uint32_t command_aiclk = read_aiclk_via_command();
            std::optional<uint32_t> provider_aiclk;
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (true) {
                provider_aiclk = tt_device->get_firmware_info_provider()->get_clock_freq();
                if (provider_aiclk == command_aiclk || std::chrono::steady_clock::now() >= deadline) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }

            ASSERT_TRUE(provider_aiclk.has_value());
            EXPECT_EQ(provider_aiclk.value(), command_aiclk)
                << "Telemetry AICLK never converged to the GET_AICLK value at "
                << (state == ClockState::BUSY ? "BUSY" : "IDLE") << " on chip " << chip_id;
        }
    }
}

TEST(WormholeArcMessages, WormholeArcMessagesAICLK) {
    constexpr uint32_t ms_sleep = 2000;

    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    std::set<tt::ChipId> target_chips = cluster->get_target_device_ids();
    std::unordered_map<uint32_t, TTDevice*> tt_devices;

    for (uint32_t chip_id : target_chips) {
        tt_devices.emplace(chip_id, cluster->get_tt_device(chip_id));
    }

    for (uint32_t chip_id : target_chips) {
        TTDevice* tt_device = tt_devices.at(chip_id);
        [[maybe_unused]] DeviceCommandResult result = tt_device->get_device_firmware()->send_device_command(
            wormhole::ARC_MSG_COMMON_PREFIX |
                tt_device->get_architecture_implementation()->get_firmware_message_go_busy(),
            {0, 0},
            timeout::FIRMWARE_MESSAGE_TIMEOUT);
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(ms_sleep));

    for (uint32_t chip_id : target_chips) {
        TTDevice* tt_device = tt_devices.at(chip_id);
        uint32_t aiclk = tt_device->get_clock();

        // TODO #781: For now expect only that busy val is something larger than idle val.
        EXPECT_GT(aiclk, wormhole::AICLK_IDLE_VAL);

        [[maybe_unused]] DeviceCommandResult result = tt_device->get_device_firmware()->send_device_command(
            wormhole::ARC_MSG_COMMON_PREFIX |
                tt_device->get_architecture_implementation()->get_firmware_message_go_idle(),
            {0, 0},
            timeout::FIRMWARE_MESSAGE_TIMEOUT);
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(ms_sleep));

    for (uint32_t chip_id : target_chips) {
        uint32_t aiclk = tt_devices.at(chip_id)->get_clock();

        EXPECT_EQ(aiclk, wormhole::AICLK_IDLE_VAL);
    }
}

TEST(WormholeArcMessages, MultipleThreadsArcMessages) {
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    constexpr uint32_t num_loops = 1000;

    for (uint32_t chip_id : cluster->get_target_device_ids()) {
        TTDevice* tt_device = cluster->get_tt_device(chip_id);

        auto harvesting_mask_cluster_desc = cluster->get_cluster_description()->get_harvesting_masks(chip_id);

        // Both threads drive the same firmware command path; the named ARC mutexes serialize them
        // exactly as they serialized the per-thread ArcMessenger instances this test used to create.
        auto harvesting_loop = [&]() {
            for (uint32_t loop = 0; loop < num_loops; loop++) {
                DeviceCommandResult result = tt_device->get_device_firmware()->send_device_command(
                    wormhole::ARC_MSG_COMMON_PREFIX |
                        static_cast<uint32_t>(wormhole::arc_message_type::ARC_GET_HARVESTING),
                    {0, 0},
                    timeout::FIRMWARE_MESSAGE_TIMEOUT);

                EXPECT_EQ(
                    CoordinateManager::shuffle_tensix_harvesting_mask(
                        tt::ARCH::WORMHOLE_B0, result.return_values.at(0)),
                    harvesting_mask_cluster_desc.tensix_harvesting_mask);
            }
        };

        std::thread thread0(harvesting_loop);
        std::thread thread1(harvesting_loop);

        thread0.join();
        thread1.join();
    }
}
