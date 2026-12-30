// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "firmware_telemetry/quasar_smc_telemetry_reader.hpp"

#include <fmt/format.h>

#include <cstdint>
#include <tt-logger/tt-logger.hpp>

#include "tt-umd/tt_device/protocol/device_protocol.hpp"
#include "tt-umd/types/register_access_width.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

namespace {

// Cold SCRATCH[4], as an offset from the SMC's register block: the firmware writes the table's
// address here once the table is complete, and 0 means it has not published one.
constexpr uint64_t TELEMETRY_POINTER_OFFSET = 0x2810;

// The firmware publishes SMC-local addresses, which carry the SMC's own 0xC0000000 window in the
// top bits; the rest is the offset into the register block the host reaches by SPA.
constexpr uint32_t SMC_OFFSET_BITS = 0x0FFFFFFF;

// The table is a firmware static, so it lies in the SMC RAM the firmware runs from (ram0 in
// tt-system-firmware's tt_grendel_smc.dtsi), given here as SMC-local addresses. The rest of the
// register block holds registers that are not safe to read, so no table outside RAM is followed.
constexpr uint64_t SMC_RAM_START = 0xC0067000;
constexpr uint64_t SMC_RAM_END = 0xC0158000;

// Table layout: {u32 version, u32 entry_count, {u16 tag, u16 offset}[entry_count],
// u32 data[entry_count]}, where an entry's offset indexes data.
constexpr uint64_t ENTRY_COUNT_OFFSET = 0x4;
constexpr uint64_t TAG_TABLE_OFFSET = 0x8;
constexpr uint64_t WORD_SIZE = sizeof(uint32_t);

// Tags are uint8_t, so a table with more entries than that has not come from the firmware.
constexpr uint32_t MAX_ENTRY_COUNT = 256;

// Unused table slots carry tag 0, so it never names a value.
constexpr uint16_t UNUSED_TAG = 0;

// The SMC is addressed by SPA alone, which the protocol serves on NOC0 with no core coordinate.
constexpr tt_xy_pair NO_COORDINATE{0, 0};

}  // namespace

QuasarSmcTelemetryReader::QuasarSmcTelemetryReader(DeviceProtocol* device_protocol, uint64_t smc_base) :
    device_protocol_(device_protocol), smc_base_(smc_base) {
    UMD_ASSERT(device_protocol_ != nullptr, error::RuntimeError, "QuasarSmcTelemetryReader requires a DeviceProtocol.");
}

uint32_t QuasarSmcTelemetryReader::read_entry(uint8_t tag, [[maybe_unused]] NocId noc_id) {
    const std::optional<uint64_t> value_address = find_value_address(tag);
    if (!value_address.has_value()) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format(
                "Telemetry entry {} not available. You can use is_entry_available() to check if the entry is "
                "available.",
                tag));
    }
    return read_word(*value_address);
}

bool QuasarSmcTelemetryReader::is_entry_available(uint8_t tag, [[maybe_unused]] NocId noc_id) {
    return find_value_address(tag).has_value();
}

std::optional<uint64_t> QuasarSmcTelemetryReader::find_value_address(uint8_t tag) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!table_found_) {
        locate_table();
    }

    const auto it = value_addresses_.find(tag);
    if (it == value_addresses_.end()) {
        return std::nullopt;
    }
    return it->second;
}

void QuasarSmcTelemetryReader::locate_table() {
    const uint32_t pointer = read_word(smc_base_ + TELEMETRY_POINTER_OFFSET);
    if (pointer == 0) {
        return;
    }

    // Every check below runs before the access it guards: a pointer that is not the firmware's
    // (a stale or test value) must not lead the reader out of the SMC's RAM.
    if (pointer % WORD_SIZE != 0 || pointer < SMC_RAM_START || pointer + TAG_TABLE_OFFSET > SMC_RAM_END) {
        refuse_pointer(pointer);
        return;
    }
    const uint64_t table = smc_base_ + (pointer & SMC_OFFSET_BITS);
    const uint32_t entry_count = read_word(table + ENTRY_COUNT_OFFSET);
    // The firmware fills the table before publishing it, so no entries means it is not written yet.
    if (entry_count == 0) {
        return;
    }
    // Each entry has one tag-table word and one data word.
    if (entry_count > MAX_ENTRY_COUNT || pointer + TAG_TABLE_OFFSET + 2 * WORD_SIZE * entry_count > SMC_RAM_END) {
        refuse_pointer(pointer);
        return;
    }

    const uint64_t data = table + TAG_TABLE_OFFSET + WORD_SIZE * entry_count;
    for (uint32_t i = 0; i < entry_count; ++i) {
        const uint32_t entry = read_word(table + TAG_TABLE_OFFSET + WORD_SIZE * i);
        const uint16_t entry_tag = entry & 0xFFFF;
        const uint16_t data_index = entry >> 16;
        if (entry_tag == UNUSED_TAG || entry_tag > UINT8_MAX) {
            continue;
        }
        if (data_index >= entry_count) {
            log_warning(
                LogUMD,
                "Ignoring SMC telemetry tag {}: its value index {} is past the table's {} entries.",
                entry_tag,
                data_index,
                entry_count);
            continue;
        }
        value_addresses_.emplace(static_cast<uint8_t>(entry_tag), data + WORD_SIZE * data_index);
    }

    table_found_ = true;
    log_debug(LogUMD, "Found the SMC telemetry table at 0x{:x} with {} entries.", table, entry_count);
}

void QuasarSmcTelemetryReader::refuse_pointer(uint32_t pointer) {
    if (pointer == refused_pointer_) {
        return;
    }
    log_warning(
        LogUMD,
        "Ignoring the SMC telemetry table pointer 0x{:x}: it does not name a valid table in the SMC's RAM.",
        pointer);
    refused_pointer_ = pointer;
}

uint32_t QuasarSmcTelemetryReader::read_word(uint64_t addr) {
    uint32_t word = 0;
    device_protocol_->read_ctrl(&word, NO_COORDINATE, addr, sizeof(word), NocId::NOC0, RegisterAccessWidth::BITS32);
    return word;
}

}  // namespace tt::umd
