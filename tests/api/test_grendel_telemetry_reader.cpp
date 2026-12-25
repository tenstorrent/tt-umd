// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// The telemetry a Grendel device's SMC firmware publishes, read through TTDevice.
//
// These need a Grendel device bound to the driver and skip when there is none. Whether the SMC
// runs firmware that has published its table decides which of the scenarios below applies: CI's
// ttsim image runs none, a firmware-booting environment does. The only register touched directly
// is cold SCRATCH 4, and only read: the firmware publishes the table's address there.

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>

#include "tt-umd/firmware_telemetry/firmware_telemetry_reader.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_types.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/telemetry.hpp"

using namespace tt::umd;

namespace {

// Cold SCRATCH 4 of the Keraunos I/O chiplet's SMC.
constexpr uint64_t TELEMETRY_POINTER = 0x1202002810;

// Grendel addresses are flat; LITERAL keeps TTDevice from translating the origin coordinate.
constexpr CoreCoord TELEMETRY_POINTER_CORE{0, 0, tt::CoreType::UNSPECIFIED, tt::CoordSystem::LITERAL};

class GrendelTelemetryReaderTest : public ::testing::Test {
protected:
    void SetUp() override {
        for (int device_id : PCIDevice::enumerate_devices()) {
            if (PCIDevice(device_id).get_arch() == tt::ARCH::QUASAR) {
                device_ = create_tt_device(device_id, IODeviceType::PCIe);
                return;
            }
        }
        GTEST_SKIP() << "No Grendel device is bound to the driver.";
    }

    bool table_published() {
        uint32_t pointer = 0;
        device_->read_data(&pointer, TELEMETRY_POINTER_CORE, TELEMETRY_POINTER, sizeof(pointer), NocId::NOC0);
        return pointer != 0;
    }

    std::unique_ptr<TTDevice> device_;
};

TEST_F(GrendelTelemetryReaderTest, ProvidesAReader) { EXPECT_NE(device_->get_firmware_telemetry_reader(), nullptr); }

TEST_F(GrendelTelemetryReaderTest, NoTagIsAvailableBeforeTheFirmwarePublishesItsTable) {
    if (table_published()) {
        GTEST_SKIP() << "The SMC firmware has published its telemetry table.";
    }

    EXPECT_FALSE(device_->get_firmware_telemetry_reader()->is_entry_available(TelemetryTag::CM_FW_VERSION));
}

TEST_F(GrendelTelemetryReaderTest, ReadsTheFirmwareVersionOncePublished) {
    if (!table_published()) {
        GTEST_SKIP() << "The SMC firmware has not published a telemetry table.";
    }
    FirmwareTelemetryReader* reader = device_->get_firmware_telemetry_reader();

    ASSERT_TRUE(reader->is_entry_available(TelemetryTag::CM_FW_VERSION));
    EXPECT_NE(reader->read_entry(TelemetryTag::CM_FW_VERSION), 0u);
}

TEST_F(GrendelTelemetryReaderTest, BoardIdIsAvailableOncePublished) {
    if (!table_published()) {
        GTEST_SKIP() << "The SMC firmware has not published a telemetry table.";
    }
    FirmwareTelemetryReader* reader = device_->get_firmware_telemetry_reader();

    EXPECT_TRUE(reader->is_entry_available(TelemetryTag::BOARD_ID_HIGH));
    EXPECT_TRUE(reader->is_entry_available(TelemetryTag::BOARD_ID_LOW));
}

}  // namespace
