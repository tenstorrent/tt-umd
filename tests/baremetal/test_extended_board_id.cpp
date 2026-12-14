// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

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

using namespace tt::umd;
using namespace tt::umd::test_utils;

namespace {

// Serves a fixed telemetry table; a tag missing from it is one the firmware does not publish.
class FakeTelemetryReader : public FirmwareTelemetryReader {
public:
    explicit FakeTelemetryReader(std::map<uint8_t, uint32_t> entries) : entries_(std::move(entries)) {}

    uint32_t read_entry(uint8_t tag, NocId) override { return entries_.at(tag); }

    bool is_entry_available(uint8_t tag, NocId) override { return entries_.count(tag) != 0; }

private:
    std::map<uint8_t, uint32_t> entries_;
};

std::optional<std::string> read_extended_board_id(std::map<uint8_t, uint32_t> telemetry_entries) {
    FakeTelemetryReader telemetry(std::move(telemetry_entries));
    MockDeviceProtocol protocol;
    FirmwareInfoProviderImplementation provider(
        FirmwareBundleVersion(19, 13, 0),
        tt::ARCH::BLACKHOLE,
        &protocol,
        {},
        {},
        &telemetry,
        [](void*, uint64_t, size_t, NocId) {});
    return provider.get_extended_board_id();
}

}  // namespace

TEST(ExtendedBoardId, ReportsAllTwentyDigits) {
    EXPECT_EQ(
        read_extended_board_id({
            {TelemetryTag::FW_CAPABILITIES_0, 0x4},
            {TelemetryTag::BOARD_ID_EXT_HIGH, 0x1000},
            {TelemetryTag::BOARD_ID_EXT_MIDDLE, 0x07810212},
            {TelemetryTag::BOARD_ID_EXT_LOW, 0x26451234},
        }),
        "10000781021226451234");
}

// On a board flashed with a 16-digit ID the tags repeat the legacy board ID, which get_board_id() already reports.
TEST(ExtendedBoardId, UnavailableOnBoardWithSixteenDigitId) {
    EXPECT_EQ(
        read_extended_board_id({
            {TelemetryTag::FW_CAPABILITIES_0, 0x3},
            {TelemetryTag::BOARD_ID_EXT_HIGH, 0x0},
            {TelemetryTag::BOARD_ID_EXT_MIDDLE, 0x10000781},
            {TelemetryTag::BOARD_ID_EXT_LOW, 0x22645234},
        }),
        std::nullopt);
}
