// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// QuasarSmcTelemetryReader against a fake SMC: a mock protocol serving the words a Grendel SMC
// firmware would leave in its register block. The layout is the one tt-system-firmware's Grendel
// SMC publishes (lib/tenstorrent/gr_smc/telemetry_gr.c): the SMC-local address of
// {u32 version, u32 entry_count, {u16 tag, u16 offset}[entry_count], u32 data[entry_count]} in cold
// SCRATCH 4, and a tag's value at data[offset].

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <thread>
#include <tuple>
#include <vector>

#include "firmware_telemetry/quasar_smc_telemetry_reader.hpp"
#include "tests/test_utils/protocol_mocks.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/telemetry.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt-umd/utils/error.hpp"

using namespace tt::umd;
using namespace tt::umd::test_utils;
using ::testing::_;
using ::testing::Invoke;
using ::testing::NiceMock;

namespace {

// The Keraunos I/O chiplet's SMC: its 32 MiB block of system physical addresses, and cold SCRATCH 4
// inside it.
constexpr uint64_t SMC_BASE = 0x1202000000;
constexpr uint64_t SMC_END = 0x1204000000;
constexpr uint64_t TELEMETRY_POINTER = 0x1202002810;

// The table at SMC-local 0xC0070000, in SMC RAM, which the host reaches at SPA 0x1202070000.
constexpr uint32_t TABLE_SMC_LOCAL = 0xC0070000;
constexpr uint64_t TABLE = 0x1202070000;

constexpr uint32_t CM_FW_VERSION_VALUE = 0x00120300;
constexpr uint32_t BOARD_ID_HIGH_VALUE = 0x0000a5a5;
constexpr uint32_t BOARD_ID_LOW_VALUE = 0x12345678;

// The three tags the Grendel firmware publishes. Offsets deliberately differ from positions, so a
// value is found only through its tag's offset field.
const std::map<uint64_t, uint32_t> GRENDEL_TABLE = {
    {TABLE + 0x00, 0x00000100},           // version
    {TABLE + 0x04, 3},                    // entry_count
    {TABLE + 0x08, 0x0000001d},           // CM_FW_VERSION (29), offset 0
    {TABLE + 0x0c, 0x00020001},           // BOARD_ID_HIGH (1), offset 2
    {TABLE + 0x10, 0x00010002},           // BOARD_ID_LOW (2), offset 1
    {TABLE + 0x14, CM_FW_VERSION_VALUE},  // data[0]
    {TABLE + 0x18, BOARD_ID_LOW_VALUE},   // data[1]
    {TABLE + 0x1c, BOARD_ID_HIGH_VALUE},  // data[2]
};

// SMC words the mock protocol serves. The SMC's addresses exist only in NOC0's address space, so an
// access on any other NOC fails the test, as does any access outside the block or any write.
// Unwritten words in the SMC block read 0.
class FakeSmc {
public:
    FakeSmc() {
        ON_CALL(protocol_, read_ctrl(_, _, _, _, _, _))
            .WillByDefault(
                Invoke([this](void* dst, tt_xy_pair, uint64_t addr, size_t size, NocId noc, RegisterAccessWidth) {
                    read(dst, addr, size, noc);
                }));
        ON_CALL(protocol_, read_data(_, _, _, _, _, _))
            .WillByDefault(Invoke([this](void* dst, tt_xy_pair, uint64_t addr, size_t size, NocId noc, IoOrdering) {
                read(dst, addr, size, noc);
            }));
        EXPECT_CALL(protocol_, write_ctrl(_, _, _, _, _, _)).Times(0);
        EXPECT_CALL(protocol_, write_data(_, _, _, _, _, _)).Times(0);
        EXPECT_CALL(protocol_, write_to_core_range(_, _, _, _, _, _)).Times(0);
    }

    void publish(uint32_t smc_local_pointer) { words_[TELEMETRY_POINTER] = smc_local_pointer; }

    void store(const std::map<uint64_t, uint32_t>& words) {
        for (const auto& [addr, value] : words) {
            words_[addr] = value;
        }
    }

    void store(uint64_t addr, uint32_t value) { words_[addr] = value; }

    DeviceProtocol* protocol() { return &protocol_; }

private:
    void read(void* dst, uint64_t addr, size_t size, NocId noc) {
        if (noc != NocId::NOC0) {
            ADD_FAILURE() << "SMC read over a NOC other than NOC0 (" << static_cast<int>(noc) << ")";
        }
        for (size_t offset = 0; offset < size; offset += sizeof(uint32_t)) {
            const uint64_t word_addr = addr + offset;
            uint32_t value = 0xffffffff;
            if (word_addr < SMC_BASE || word_addr + sizeof(uint32_t) > SMC_END) {
                ADD_FAILURE() << "Read outside the SMC block at 0x" << std::hex << word_addr;
            } else if (noc == NocId::NOC0) {
                auto it = words_.find(word_addr);
                value = it == words_.end() ? 0 : it->second;
            }
            std::memcpy(static_cast<uint8_t*>(dst) + offset, &value, std::min(sizeof(value), size - offset));
        }
    }

    NiceMock<MockDeviceProtocol> protocol_;
    std::map<uint64_t, uint32_t> words_;
};

class QuasarSmcTelemetryReaderTest : public ::testing::Test {
protected:
    void publish_grendel_table() {
        smc_.store(GRENDEL_TABLE);
        smc_.publish(TABLE_SMC_LOCAL);
    }

    FakeSmc smc_;
    QuasarSmcTelemetryReader reader_{smc_.protocol(), SMC_BASE};
};

TEST(QuasarSmcTelemetryReader, ConstructionAccessesNothing) {
    MockDeviceProtocol protocol;
    EXPECT_CALL(protocol, read_ctrl(_, _, _, _, _, _)).Times(0);
    EXPECT_CALL(protocol, read_data(_, _, _, _, _, _)).Times(0);
    EXPECT_CALL(protocol, write_ctrl(_, _, _, _, _, _)).Times(0);
    EXPECT_CALL(protocol, write_data(_, _, _, _, _, _)).Times(0);

    QuasarSmcTelemetryReader reader(&protocol, SMC_BASE);
}

TEST_F(QuasarSmcTelemetryReaderTest, NoTagIsAvailableBeforeTheTableIsPublished) {
    EXPECT_FALSE(reader_.is_entry_available(TelemetryTag::CM_FW_VERSION));
}

TEST_F(QuasarSmcTelemetryReaderTest, ReadingBeforeTheTableIsPublishedThrows) {
    EXPECT_THROW(reader_.read_entry(TelemetryTag::CM_FW_VERSION), error::UmdException<error::RuntimeError>);
}

TEST_F(QuasarSmcTelemetryReaderTest, FindsTheTableOnceItIsPublished) {
    ASSERT_FALSE(reader_.is_entry_available(TelemetryTag::CM_FW_VERSION));

    publish_grendel_table();

    EXPECT_TRUE(reader_.is_entry_available(TelemetryTag::CM_FW_VERSION));
    EXPECT_EQ(reader_.read_entry(TelemetryTag::CM_FW_VERSION), CM_FW_VERSION_VALUE);
}

TEST_F(QuasarSmcTelemetryReaderTest, ATagNotInTheTableIsUnavailable) {
    publish_grendel_table();

    EXPECT_FALSE(reader_.is_entry_available(TelemetryTag::ASIC_TEMPERATURE));
}

TEST_F(QuasarSmcTelemetryReaderTest, ReadingATagNotInTheTableThrows) {
    publish_grendel_table();

    EXPECT_THROW(reader_.read_entry(TelemetryTag::ASIC_TEMPERATURE), error::UmdException<error::RuntimeError>);
}

// A value the firmware updates after publishing is what the next read returns.
TEST_F(QuasarSmcTelemetryReaderTest, ReadsTheValueFromTheDeviceOnEveryCall) {
    publish_grendel_table();
    ASSERT_EQ(reader_.read_entry(TelemetryTag::CM_FW_VERSION), CM_FW_VERSION_VALUE);

    smc_.store(TABLE + 0x14, 0x00130000);

    EXPECT_EQ(reader_.read_entry(TelemetryTag::CM_FW_VERSION), 0x00130000u);
}

// The SMC is reached over NOC0 whichever NOC the caller names (FakeSmc answers only on NOC0).
class QuasarSmcTelemetryReaderNocTest : public QuasarSmcTelemetryReaderTest,
                                        public ::testing::WithParamInterface<NocId> {};

TEST_P(QuasarSmcTelemetryReaderNocTest, ServesTheValueOverNoc0) {
    publish_grendel_table();

    EXPECT_EQ(reader_.read_entry(TelemetryTag::CM_FW_VERSION, GetParam()), CM_FW_VERSION_VALUE);
}

INSTANTIATE_TEST_SUITE_P(
    CallerNocs,
    QuasarSmcTelemetryReaderNocTest,
    ::testing::Values(NocId::NOC1, NocId::SYSTEM_NOC),
    [](const ::testing::TestParamInfo<NocId>& info) { return info.param == NocId::NOC1 ? "Noc1" : "SystemNoc"; });

TEST_F(QuasarSmcTelemetryReaderTest, ConcurrentFirstUseFindsTheTable) {
    publish_grendel_table();

    std::vector<uint32_t> values(8, 0);
    std::vector<std::thread> threads;
    threads.reserve(values.size());
    for (size_t i = 0; i < values.size(); i++) {
        threads.emplace_back([this, &values, i] { values[i] = reader_.read_entry(TelemetryTag::CM_FW_VERSION); });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }

    EXPECT_THAT(values, ::testing::Each(CM_FW_VERSION_VALUE));
}

// Every tag the Grendel firmware publishes, and the value it holds.
class QuasarSmcTelemetryReaderGrendelTagTest : public QuasarSmcTelemetryReaderTest,
                                               public ::testing::WithParamInterface<std::tuple<uint8_t, uint32_t>> {};

TEST_P(QuasarSmcTelemetryReaderGrendelTagTest, ReadsThePublishedValue) {
    const auto [tag, value] = GetParam();
    publish_grendel_table();

    EXPECT_TRUE(reader_.is_entry_available(tag));
    EXPECT_EQ(reader_.read_entry(tag), value);
}

INSTANTIATE_TEST_SUITE_P(
    GrendelTags,
    QuasarSmcTelemetryReaderGrendelTagTest,
    ::testing::Values(
        std::tuple<uint8_t, uint32_t>(TelemetryTag::CM_FW_VERSION, CM_FW_VERSION_VALUE),
        std::tuple<uint8_t, uint32_t>(TelemetryTag::BOARD_ID_HIGH, BOARD_ID_HIGH_VALUE),
        std::tuple<uint8_t, uint32_t>(TelemetryTag::BOARD_ID_LOW, BOARD_ID_LOW_VALUE)),
    [](const ::testing::TestParamInfo<std::tuple<uint8_t, uint32_t>>& info) {
        switch (std::get<0>(info.param)) {
            case TelemetryTag::CM_FW_VERSION:
                return "CmFwVersion";
            case TelemetryTag::BOARD_ID_HIGH:
                return "BoardIdHigh";
            default:
                return "BoardIdLow";
        }
    });

// A table that would reach outside the SMC block counts as unpublished, and the reader issues no
// access outside the block finding that out (FakeSmc fails the test on one).
struct OutOfBlockTable {
    const char* name;
    uint32_t smc_local_pointer;
    std::map<uint64_t, uint32_t> words;
};

class QuasarSmcTelemetryReaderOutOfBlockTest : public QuasarSmcTelemetryReaderTest,
                                               public ::testing::WithParamInterface<OutOfBlockTable> {};

TEST_P(QuasarSmcTelemetryReaderOutOfBlockTest, TreatsTheTableAsUnpublished) {
    smc_.store(GetParam().words);
    smc_.publish(GetParam().smc_local_pointer);

    EXPECT_FALSE(reader_.is_entry_available(TelemetryTag::CM_FW_VERSION));
}

INSTANTIATE_TEST_SUITE_P(
    Tables,
    QuasarSmcTelemetryReaderOutOfBlockTest,
    ::testing::Values(
        // Lands at SPA 0x1205000000, past the block.
        OutOfBlockTable{"PointerPastTheBlock", 0xC3000000, {}},
        // Header starts in the block's last word (SPA 0x1203fffffc); entry_count would be past it.
        OutOfBlockTable{"HeaderStraddlesTheBlockEnd", 0xC1FFFFFC, {{0x1203fffffc, 0x00000100}}},
        // Header in SMC RAM, but 0x01000000 entries span 128 MiB.
        OutOfBlockTable{
            "EntriesReachPastTheBlock", TABLE_SMC_LOCAL, {{TABLE + 0x00, 0x00000100}, {TABLE + 0x04, 0x01000000}}},
        // Header in the block's last 16 bytes; three entries' tags and data would end at 0x1204000010.
        OutOfBlockTable{"TableStraddlesTheBlockEnd", 0xC1FFFFF0, {{0x1203fffff0, 0x00000100}, {0x1203fffff4, 3}}},
        // A one-entry table ending exactly at the block end, whose CM_FW_VERSION (29) names value
        // offset 0xffff, far past the block.
        OutOfBlockTable{
            "ValuePastTheBlockEnd",
            0xC1FFFFF0,
            {{0x1203fffff0, 0x00000100}, {0x1203fffff4, 1}, {0x1203fffff8, 0xffff001d}}}),
    [](const ::testing::TestParamInfo<OutOfBlockTable>& info) { return info.param.name; });

}  // namespace
