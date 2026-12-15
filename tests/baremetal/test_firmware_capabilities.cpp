// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>

#include "tests/test_utils/protocol_mocks.hpp"
#include "tt-umd/firmware/firmware_info_provider_implementation.hpp"
#include "tt-umd/firmware_telemetry/firmware_telemetry_reader.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/telemetry.hpp"
#include "tt-umd/utils/semver.hpp"

using namespace tt::umd;
using namespace tt::umd::test_utils;
using ::testing::NiceMock;

namespace {

// Serves a fixed set of telemetry entries.
class FakeTelemetryReader : public FirmwareTelemetryReader {
public:
    explicit FakeTelemetryReader(std::map<uint8_t, uint32_t> entries) : entries_(std::move(entries)) {}

    uint32_t read_entry(uint8_t tag, NocId /*noc_id*/) override { return entries_.at(tag); }

    bool is_entry_available(uint8_t tag, NocId /*noc_id*/) override { return entries_.count(tag) != 0; }

private:
    std::map<uint8_t, uint32_t> entries_;
};

struct DeviceEventsCapabilityCase {
    std::string name;
    uint32_t capabilities_word;
    uint32_t active_config_word;
    std::optional<bool> supported;
    std::optional<bool> enabled;
};

class DeviceEventsCapabilityTest : public ::testing::TestWithParam<DeviceEventsCapabilityCase> {};

}  // namespace

// Blackhole 19.18 firmware reports device events in bit 4 of tags 78 and 79; the neighbouring bits belong to other
// features.
TEST_P(DeviceEventsCapabilityTest, DecodesBit4OfBothWords) {
    NiceMock<MockDeviceProtocol> protocol;
    FakeTelemetryReader telemetry({
        {static_cast<uint8_t>(TelemetryTag::FW_CAPABILITIES_0), GetParam().capabilities_word},
        {static_cast<uint8_t>(TelemetryTag::FW_ACTIVE_CONFIG_0), GetParam().active_config_word},
    });
    // Capabilities come from telemetry alone; nothing here reads ARC memory.
    const auto read_arc = [](void* /*mem_ptr*/, uint64_t /*arc_addr_offset*/, size_t /*size*/, NocId /*noc_id*/) {
        ADD_FAILURE() << "Unexpected ARC read";
    };
    const FirmwareInfoProviderImplementation fw_info(
        FirmwareBundleVersion(19, 18, 0), tt::ARCH::BLACKHOLE, &protocol, {8, 0}, {8, 0}, &telemetry, read_arc);

    EXPECT_EQ(fw_info.is_capability_supported(FirmwareCapability::DEVICE_EVENTS), GetParam().supported);
    EXPECT_EQ(fw_info.is_capability_enabled(FirmwareCapability::DEVICE_EVENTS), GetParam().enabled);
}

INSTANTIATE_TEST_SUITE_P(
    FirmwareCapabilities,
    DeviceEventsCapabilityTest,
    ::testing::Values(
        DeviceEventsCapabilityCase{"SupportedAndEnabled", 0x10, 0x10, true, true},
        DeviceEventsCapabilityCase{"SupportedButDisabled", 0x10, 0x00, true, false},
        // Enabled is only answered for firmware that supports the feature.
        DeviceEventsCapabilityCase{"OnlyNeighbouringBitsSet", 0x28, 0x28, false, std::nullopt}),
    [](const ::testing::TestParamInfo<DeviceEventsCapabilityCase>& info) { return info.param.name; });
