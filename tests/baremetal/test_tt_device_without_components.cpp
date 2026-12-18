// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <memory>

#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/tt_device_model/tt_device_model.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/dma.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/utils/semver.hpp"

using namespace tt::umd;

namespace {

// A model with none of the optional components, so a TTDevice built on it shows what the base API reports for each
// one that is absent.
class ModelWithoutComponents : public TTDeviceModel {
public:
    DeviceProtocol *get_device_protocol() override { return nullptr; }

    DeviceFirmware *get_device_firmware() override { return nullptr; }

    ArchitectureImplementation *get_architecture_impl() override { return nullptr; }

    SocArchDescriptor *get_soc_arch_descriptor() override { return nullptr; }

    SystemMemoryAllocator *get_system_memory_allocator() override { return nullptr; }

    RiscReset *get_risc_reset() override { return nullptr; }

    std::unique_ptr<IoWindow> create_io_window(TargetIoWindowConfig, HostIoWindowConfig, IoOrdering) override {
        return nullptr;
    }

    std::shared_ptr<SocArchDescriptor> get_shared_soc_arch_descriptor() override { return nullptr; }
};

}  // namespace

TEST(TTDeviceWithoutComponents, BusHangCheckReportsNoHang) {
    TTDevice device(std::make_unique<ModelWithoutComponents>());

    EXPECT_FALSE(device.is_bus_hung());
}

TEST(TTDeviceWithoutComponents, NocHangCheckReportsNoHang) {
    TTDevice device(std::make_unique<ModelWithoutComponents>());

    EXPECT_FALSE(device.is_noc_hung(NocId::NOC0));
}

TEST(TTDeviceWithoutComponents, FirmwareInfoProviderIsNull) {
    TTDevice device(std::make_unique<ModelWithoutComponents>());

    EXPECT_EQ(device.get_firmware_info_provider(), nullptr);
}

TEST(TTDeviceWithoutComponents, FirmwareTelemetryReaderIsNull) {
    TTDevice device(std::make_unique<ModelWithoutComponents>());

    EXPECT_EQ(device.get_firmware_telemetry_reader(), nullptr);
}

TEST(TTDeviceWithoutComponents, FirmwareVersionIsDefault) {
    TTDevice device(std::make_unique<ModelWithoutComponents>());

    EXPECT_EQ(device.get_firmware_version(), FirmwareBundleVersion{});
}

TEST(TTDeviceWithoutComponents, BoardIdIsZero) {
    TTDevice device(std::make_unique<ModelWithoutComponents>());

    EXPECT_EQ(device.get_board_id(), 0);
}

TEST(TTDeviceWithoutComponents, BoardTypeIsCustom) {
    TTDevice device(std::make_unique<ModelWithoutComponents>());

    EXPECT_EQ(device.get_board_type(), tt::BoardType::CUSTOM_BOARD);
}

TEST(TTDeviceWithoutComponents, AsicLocationIsZero) {
    TTDevice device(std::make_unique<ModelWithoutComponents>());

    EXPECT_EQ(device.get_asic_location(), 0);
}

TEST(TTDeviceWithoutComponents, AsicTemperatureIsZero) {
    TTDevice device(std::make_unique<ModelWithoutComponents>());

    EXPECT_EQ(device.get_asic_temperature(), 0.0);
}

TEST(TTDeviceWithoutComponents, ClockFreqIsZero) {
    TTDevice device(std::make_unique<ModelWithoutComponents>());

    EXPECT_EQ(device.get_clock_freq(), 0);
}

TEST(TTDeviceWithoutComponents, MaxClockFreqIsZero) {
    TTDevice device(std::make_unique<ModelWithoutComponents>());

    EXPECT_EQ(device.get_max_clock_freq(), 0);
}

// The bounce-buffer DMA calls fall back to regular IO instead, which needs a device that can do IO, so only the
// zero-copy queries are pinned here.
TEST(TTDeviceWithoutComponents, ZeroCopyQueriesReportNoDma) {
    TTDevice device(std::make_unique<ModelWithoutComponents>());

    EXPECT_EQ(device.dma_write_zero_copy_check(), DmaTransferState::IDLE);
    EXPECT_EQ(device.dma_read_zero_copy_check(), DmaTransferState::IDLE);
    EXPECT_EQ(device.dma_zero_copy_max_size(0x0), 0);
}
