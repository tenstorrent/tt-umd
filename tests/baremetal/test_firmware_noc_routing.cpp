// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "tests/test_utils/protocol_mocks.hpp"
#include "tt-umd/arch/blackhole_implementation.hpp"
#include "tt-umd/firmware/firmware_info_provider_implementation.hpp"
#include "tt-umd/firmware_telemetry/arc_telemetry_reader.hpp"
#include "tt-umd/firmware_telemetry/smbus_arc_telemetry_reader.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/telemetry.hpp"
#include "tt-umd/types/wormhole_telemetry.hpp"

using namespace tt::umd;
using namespace tt::umd::test_utils;
using ::testing::_;
using ::testing::Invoke;
using ::testing::NiceMock;

namespace {

const tt_xy_pair ARC_CORE_NOC0{8, 0};
const tt_xy_pair ARC_CORE_NOC1{8, 11};

// Where the fake Blackhole firmware publishes its telemetry table and values.
constexpr uint32_t BH_TELEMETRY_TABLE_ADDR = 0x1000;
constexpr uint32_t BH_TELEMETRY_VALUES_ADDR = 0x2000;

struct NocRoutingCase {
    std::string name;
    tt::ARCH arch;
    std::function<void(FirmwareTelemetryReader&, const FirmwareInfoProvider&)> read_on_noc1;
};

// Builds the firmware layer on NOC1 while the thread is on NOC0, and serves ARC reads only on NOC1:
// any read on NOC0, or on the NOC0 ARC coordinate, is an unexpected call.
class FirmwareNocRoutingTest : public ::testing::TestWithParam<NocRoutingCase> {
protected:
    void SetUp() override {
        if (GetParam().arch == tt::ARCH::BLACKHOLE) {
            publish_blackhole_telemetry();
        } else {
            publish_wormhole_legacy_telemetry();
        }

        EXPECT_CALL(protocol_, read_data(_, ARC_CORE_NOC1, _, _, NocId::NOC1, _))
            .WillRepeatedly(Invoke([this](void* dst, tt_xy_pair, uint64_t addr, size_t size, NocId, IoOrdering) {
                read_arc_memory(dst, addr, size);
            }));
        EXPECT_CALL(protocol_, read_ctrl(_, ARC_CORE_NOC1, _, _, NocId::NOC1, _))
            .WillRepeatedly(
                Invoke([this](void* dst, tt_xy_pair, uint64_t addr, size_t size, NocId, RegisterAccessWidth) {
                    read_arc_memory(dst, addr, size);
                }));
    }

    void read_arc_memory(void* dst, uint64_t addr, size_t size) {
        auto* bytes = static_cast<uint8_t*>(dst);
        for (size_t offset = 0; offset < size; offset += sizeof(uint32_t)) {
            const uint32_t word = arc_memory_[addr + offset];
            std::memcpy(bytes + offset, &word, sizeof(word));
        }
    }

    // Three-entry table: AICLK = 800 MHz, ASIC temperature = 50.0 C, GDDR status = channel 0 trained, channel 1
    // failed. No FLASH_BUNDLE_VERSION entry, so the provider takes the oldest Blackhole feature map.
    void publish_blackhole_telemetry() {
        arc_memory_[blackhole::ARC_NOC_XBAR_ADDRESS_START + blackhole::SCRATCH_RAM_13] = BH_TELEMETRY_TABLE_ADDR;
        arc_memory_[blackhole::ARC_NOC_XBAR_ADDRESS_START + blackhole::SCRATCH_RAM_12] = BH_TELEMETRY_VALUES_ADDR;
        arc_memory_[BH_TELEMETRY_TABLE_ADDR + 4] = 3;
        // Each tag entry is (value offset << 16) | tag.
        arc_memory_[BH_TELEMETRY_TABLE_ADDR + 8] = (0 << 16) | TelemetryTag::AICLK;
        arc_memory_[BH_TELEMETRY_TABLE_ADDR + 12] = (1 << 16) | TelemetryTag::ASIC_TEMPERATURE;
        arc_memory_[BH_TELEMETRY_TABLE_ADDR + 16] = (2 << 16) | TelemetryTag::GDDR_STATUS;
        arc_memory_[BH_TELEMETRY_VALUES_ADDR + 0] = 800;
        arc_memory_[BH_TELEMETRY_VALUES_ADDR + 4] = 0x00320000;
        arc_memory_[BH_TELEMETRY_VALUES_ADDR + 8] = 0b1001;
    }

    // Firmware 18.3.0 publishes only the legacy SMBus block. Its AICLK word holds the current clock (500 MHz) in the
    // low half and the maximum (1000 MHz) in the high half.
    void publish_wormhole_legacy_telemetry() {
        const uint64_t base = SmBusArcTelemetryReader::DEFAULT_TELEMETRY_NOC_ADDR;
        arc_memory_[base + wormhole::LegacyTelemetryTag::FW_BUNDLE_VERSION * sizeof(uint32_t)] = 0x12030000;
        arc_memory_[base + wormhole::LegacyTelemetryTag::AICLK * sizeof(uint32_t)] = (1000 << 16) | 500;
    }

    NiceMock<MockDeviceProtocol> protocol_;
    std::map<uint64_t, uint32_t> arc_memory_;
    NocIdSwitcher thread_noc_{NocId::NOC0};
};

TEST_P(FirmwareNocRoutingTest, ReadsOnlyOnRequestedNoc) {
    const auto read_arc = [](void*, uint64_t, size_t, NocId) { ADD_FAILURE() << "Unexpected ARC read"; };

    std::unique_ptr<ArcTelemetryReader> reader = ArcTelemetryReader::create_arc_telemetry_reader(
        &protocol_, GetParam().arch, ARC_CORE_NOC0, ARC_CORE_NOC1, std::nullopt, NocId::NOC1);
    std::unique_ptr<FirmwareInfoProvider> provider = FirmwareInfoProviderImplementation::create_firmware_info_provider(
        GetParam().arch, &protocol_, ARC_CORE_NOC0, ARC_CORE_NOC1, reader.get(), read_arc, std::nullopt, NocId::NOC1);

    GetParam().read_on_noc1(*reader, *provider);
}

INSTANTIATE_TEST_SUITE_P(
    FirmwareNocRouting,
    FirmwareNocRoutingTest,
    ::testing::Values(
        NocRoutingCase{
            "BlackholeTelemetryEntry",
            tt::ARCH::BLACKHOLE,
            [](FirmwareTelemetryReader& reader, const FirmwareInfoProvider&) {
                EXPECT_EQ(reader.read_entry(TelemetryTag::AICLK, NocId::NOC1), 800);
            }},
        NocRoutingCase{
            "BlackholeClockFreq",
            tt::ARCH::BLACKHOLE,
            [](FirmwareTelemetryReader&, const FirmwareInfoProvider& provider) {
                EXPECT_EQ(provider.get_clock_freq(NocId::NOC1), 800);
            }},
        NocRoutingCase{
            "BlackholeAsicTemperature",
            tt::ARCH::BLACKHOLE,
            [](FirmwareTelemetryReader&, const FirmwareInfoProvider& provider) {
                EXPECT_EQ(provider.get_asic_temperature(NocId::NOC1), 50.0);
            }},
        NocRoutingCase{
            "BlackholeDramTrainingStatus",
            tt::ARCH::BLACKHOLE,
            [](FirmwareTelemetryReader&, const FirmwareInfoProvider& provider) {
                EXPECT_EQ(
                    provider.get_dram_training_status(2, NocId::NOC1),
                    (std::vector<tt::DramTrainingStatus>{
                        tt::DramTrainingStatus::SUCCESS, tt::DramTrainingStatus::FAIL}));
            }},
        NocRoutingCase{
            "WormholeLegacyClockFreq",
            tt::ARCH::WORMHOLE_B0,
            [](FirmwareTelemetryReader&, const FirmwareInfoProvider& provider) {
                EXPECT_EQ(provider.get_clock_freq(NocId::NOC1), 500);
            }},
        // Read through a separate SMBus reader that the provider builds on each call.
        NocRoutingCase{
            "WormholeLegacyMaxClockFreq",
            tt::ARCH::WORMHOLE_B0,
            [](FirmwareTelemetryReader&, const FirmwareInfoProvider& provider) {
                EXPECT_EQ(provider.get_max_clock_freq(NocId::NOC1), 1000);
            }}),
    [](const ::testing::TestParamInfo<NocRoutingCase>& info) { return info.param.name; });

}  // namespace
