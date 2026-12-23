// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// QuasarSmcTelemetryReader against a fake SMC: a mock protocol serving the words a Grendel SMC
// firmware would leave in its cold SCRATCH 4 and RAM. The layout is the one tt-system-firmware's Grendel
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

// The Keraunos I/O chiplet's SMC in system physical addresses: its base, its cold SCRATCH 4, and its
// RAM, which the SMC itself sees at [0xC0067000, 0xC0158000).
constexpr uint64_t SMC_BASE = 0x1202000000;
constexpr uint64_t TELEMETRY_POINTER = 0x1202002810;
constexpr uint64_t SMC_RAM_START = 0x1202067000;
constexpr uint64_t SMC_RAM_END = 0x1202158000;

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
// access on any other NOC fails the test, as does any write or any read other than cold SCRATCH 4 and
// the SMC's RAM. Unwritten words there read 0.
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
            const bool in_ram = word_addr >= SMC_RAM_START && word_addr + sizeof(uint32_t) <= SMC_RAM_END;
            if (word_addr != TELEMETRY_POINTER && !in_ram) {
                ADD_FAILURE() << "Read outside cold SCRATCH 4 and the SMC's RAM at 0x" << std::hex << word_addr;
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

TEST_F(QuasarSmcTelemetryReaderTest, AnEmptyTableIsUnpublishedUntilItIsFilled) {
    smc_.store(TABLE + 0x00, 0x00000100);  // version; entry_count reads 0
    smc_.publish(TABLE_SMC_LOCAL);
    ASSERT_FALSE(reader_.is_entry_available(TelemetryTag::CM_FW_VERSION));

    smc_.store(GRENDEL_TABLE);

    EXPECT_TRUE(reader_.is_entry_available(TelemetryTag::CM_FW_VERSION));
    EXPECT_EQ(reader_.read_entry(TelemetryTag::CM_FW_VERSION), CM_FW_VERSION_VALUE);
}

// Only the entry whose value offset is outside the table is lost, not its siblings.
TEST_F(QuasarSmcTelemetryReaderTest, ATagWhoseValueIsOutsideTheTableIsUnavailable) {
    publish_grendel_table();
    smc_.store(TABLE + 0x08, 0x0003001d);  // CM_FW_VERSION (29), offset 3 of 3 values

    EXPECT_FALSE(reader_.is_entry_available(TelemetryTag::CM_FW_VERSION));
    EXPECT_EQ(reader_.read_entry(TelemetryTag::BOARD_ID_LOW), BOARD_ID_LOW_VALUE);
}

// The whole table lies inside the SMC's RAM; only its entry count is over the limit of 256.
TEST_F(QuasarSmcTelemetryReaderTest, ATableClaimingMoreThan256EntriesIsUnpublished) {
    smc_.store({
        {TABLE + 0x00, 0x00000100},            // version
        {TABLE + 0x04, 257},                   // entry_count
        {TABLE + 0x08, 0x0000001d},            // CM_FW_VERSION (29), offset 0
        {TABLE + 0x40c, CM_FW_VERSION_VALUE},  // data[0]
    });
    smc_.publish(TABLE_SMC_LOCAL);

    EXPECT_FALSE(reader_.is_entry_available(TelemetryTag::CM_FW_VERSION));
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

// A pointer that is misaligned, or whose table would reach outside the SMC's RAM, counts as
// unpublished, and the reader reads nothing outside the RAM finding that out (FakeSmc fails the test
// if it does).
struct OutOfRamTable {
    const char* name;
    uint32_t smc_local_pointer;
    std::map<uint64_t, uint32_t> words;
};

class QuasarSmcTelemetryReaderOutOfRamTest : public QuasarSmcTelemetryReaderTest,
                                             public ::testing::WithParamInterface<OutOfRamTable> {};

TEST_P(QuasarSmcTelemetryReaderOutOfRamTest, TreatsTheTableAsUnpublished) {
    smc_.store(GetParam().words);
    smc_.publish(GetParam().smc_local_pointer);

    EXPECT_FALSE(reader_.is_entry_available(TelemetryTag::CM_FW_VERSION));
}

INSTANTIATE_TEST_SUITE_P(
    Tables,
    QuasarSmcTelemetryReaderOutOfRamTest,
    ::testing::Values(
        // Names cold SCRATCH 4 itself, in the SMC's registers.
        OutOfRamTable{"PointerBelowRam", 0xC0002810, {}},
        // A complete one-entry table holding CM_FW_VERSION, two bytes off word alignment.
        OutOfRamTable{
            "MisalignedPointer",
            0xC0070002,
            {{0x1202070006, 1}, {0x120207000a, 0x0000001d}, {0x120207000e, 0x00120300}}},
        // Version in the RAM's last word; entry_count would be past it.
        OutOfRamTable{"HeaderStraddlesTheRamEnd", 0xC0157FFC, {{0x1202157ffc, 0x00000100}}},
        // Header in the RAM's last two words; all three entries would be past it.
        OutOfRamTable{"TableStraddlesTheRamEnd", 0xC0157FF8, {{0x1202157ff8, 0x00000100}, {0x1202157ffc, 3}}}),
    [](const ::testing::TestParamInfo<OutOfRamTable>& info) { return info.param.name; });

}  // namespace
