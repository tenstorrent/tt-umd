// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include "tt-umd/firmware_telemetry/arc_telemetry_reader.hpp"
#include "tt-umd/firmware_telemetry/smbus_arc_telemetry_reader.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"
#include "tt-umd/types/wormhole_telemetry.hpp"

using namespace tt::umd;

TEST(WormholeTelemetry, BasicWormholeTelemetry) {
    std::vector<int> pci_device_ids = PCIDevice::enumerate_devices();

    for (int pci_device_id : pci_device_ids) {
        std::unique_ptr<TTDevice> tt_device = create_tt_device(pci_device_id);
        tt_device->set_power_state(PowerState::HIGH);
        tt_device->init_device();

        std::unique_ptr<ArcTelemetryReader> blackhole_arc_telemetry_reader =
            ArcTelemetryReader::create_arc_telemetry_reader(
                tt_device->get_device_protocol(),
                tt_device->get_arch(),
                tt_device->get_device_firmware()->get_firmware_noc_coord(NocId::NOC0),
                tt_device->get_device_firmware()->get_firmware_noc_coord(NocId::NOC1));

        uint32_t board_id_high =
            blackhole_arc_telemetry_reader->read_entry(wormhole::LegacyTelemetryTag::BOARD_ID_HIGH);
        uint32_t board_id_low = blackhole_arc_telemetry_reader->read_entry(wormhole::LegacyTelemetryTag::BOARD_ID_LOW);

        const uint64_t board_id = ((uint64_t)board_id_high << 32) | (board_id_low);
        EXPECT_NE(get_board_type_from_board_id(board_id), BoardType::CUSTOM_BOARD);

        tt_device->set_power_state(PowerState::LOW);
    }
}

TEST(WormholeTelemetry, WormholeTelemetryEntryAvailable) {
    std::vector<int> pci_device_ids = PCIDevice::enumerate_devices();

    for (int pci_device_id : pci_device_ids) {
        std::unique_ptr<TTDevice> tt_device = create_tt_device(pci_device_id);
        tt_device->set_power_state(PowerState::HIGH);
        tt_device->init_device();

        std::unique_ptr<ArcTelemetryReader> telemetry = ArcTelemetryReader::create_arc_telemetry_reader(
            tt_device->get_device_protocol(),
            tt_device->get_arch(),
            tt_device->get_device_firmware()->get_firmware_noc_coord(NocId::NOC0),
            tt_device->get_device_firmware()->get_firmware_noc_coord(NocId::NOC1));

        for (uint32_t telem_tag = 0; telem_tag < wormhole::LegacyTelemetryTag::NUMBER_OF_TAGS; telem_tag++) {
            EXPECT_TRUE(telemetry->is_entry_available(telem_tag));
        }

        EXPECT_FALSE(telemetry->is_entry_available(wormhole::LegacyTelemetryTag::NUMBER_OF_TAGS));

        tt_device->set_power_state(PowerState::LOW);
    }
}

TEST(TestTelemetry, CompareTwoTelemetryValues) {
    std::vector<int> pci_device_ids = PCIDevice::enumerate_devices();

    for (int pci_device_id : pci_device_ids) {
        std::unique_ptr<TTDevice> tt_device = create_tt_device(pci_device_id);
        tt_device->set_power_state(PowerState::HIGH);
        tt_device->init_device();
        FirmwareTelemetryReader* arc_telemetry_reader = tt_device->get_firmware_telemetry_reader();

        std::unique_ptr<SmBusArcTelemetryReader> smbus_telemetry_reader = std::make_unique<SmBusArcTelemetryReader>(
            tt_device->get_device_protocol(),
            tt_device->get_device_firmware()->get_firmware_noc_coord(NocId::NOC0),
            tt_device->get_device_firmware()->get_firmware_noc_coord(NocId::NOC1));

        EXPECT_EQ(
            arc_telemetry_reader->read_entry(TelemetryTag::DM_BL_FW_VERSION),
            smbus_telemetry_reader->read_entry(wormhole::LegacyTelemetryTag::DM_BL_FW_VERSION));

        EXPECT_EQ(
            arc_telemetry_reader->read_entry(TelemetryTag::DM_APP_FW_VERSION),
            smbus_telemetry_reader->read_entry(wormhole::LegacyTelemetryTag::DM_APP_FW_VERSION));

        EXPECT_EQ(
            arc_telemetry_reader->read_entry(TelemetryTag::TT_FLASH_VERSION),
            smbus_telemetry_reader->read_entry(wormhole::LegacyTelemetryTag::TT_FLASH_VERSION));

        EXPECT_EQ(
            arc_telemetry_reader->read_entry(TelemetryTag::ETH_FW_VERSION),
            smbus_telemetry_reader->read_entry(wormhole::LegacyTelemetryTag::ETH_FW_VERSION));

        tt_device->set_power_state(PowerState::LOW);
    }
}
