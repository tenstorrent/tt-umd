// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <map>
#include <utility>

#include "tt-umd/firmware_telemetry/firmware_telemetry_reader.hpp"
#include "tt-umd/types/noc_id.hpp"

namespace tt::umd::test_utils {

// Serves a fixed telemetry table; a tag missing from it is one the firmware does not publish.
class FakeTelemetryReader : public FirmwareTelemetryReader {
public:
    explicit FakeTelemetryReader(std::map<uint8_t, uint32_t> entries) : entries_(std::move(entries)) {}

    uint32_t read_entry(uint8_t tag, NocId /*noc_id*/) override { return entries_.at(tag); }

    bool is_entry_available(uint8_t tag, NocId /*noc_id*/) override { return entries_.count(tag) != 0; }

private:
    std::map<uint8_t, uint32_t> entries_;
};

}  // namespace tt::umd::test_utils
