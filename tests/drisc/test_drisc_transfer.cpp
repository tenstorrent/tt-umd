// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// Data moved by the DRISC data mover program, checked byte for byte: R reads DRAM bank 0 into host memory, W writes
// host memory into bank 0. The tests reach bank 0 through its NOC0 endpoint, independently of the DRISC.

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <tt-logger/tt-logger.hpp>
#include <tuple>
#include <vector>

#include "drisc_fixture.hpp"
#include "tt-umd/utils/error.hpp"

using namespace tt::umd;
using namespace tt::umd::drisc_test;

namespace {

constexpr uint32_t SEED = 0x21;
constexpr uint8_t UNTOUCHED = 0xCD;

// NIU_CFG_0_AXI_SUBORDINATE_ENABLE: set in NOC2AXI mode, clear in stream mode.
constexpr uint32_t NIU_CFG_0_NOC2AXI = 1u << 15;
// CSR 0x7C0 bit 3: the DRISC's L1 data cache is off.
constexpr uint32_t L1_DATA_CACHE_OFF = 1u << 3;

struct TxnCase {
    std::string name;
    DriscTest::TxnConfig config;
};

// Transaction settings decide how commands are cut, where the program's L1 arena wraps and how much overlaps.
const std::vector<TxnCase> TXN_CASES = {
    {"Default", DriscTest::DEFAULT_TXN_CONFIG},
    {"ManySmall", {4 * 1024, 4 * 1024, 14}},
    {"TwoLarge", {56 * 1024, 56 * 1024, 2}},
    {"OddSizes", {24640, 9408, 5}},  // Leave padding at the end of the arena.
};

// From one NOC flit to more than the arena holds.
const std::vector<uint32_t> SIZES = {64, 1024, 16 * 1024, 100 * 1024, 1024 * 1024, 4 * 1024 * 1024};

// A command's place in a queued test: its size, where its data is in DRAM and where in the host buffer.
struct Placement {
    uint32_t size;
    uint64_t dram_offset;
    uint64_t host_offset;
};

// 48 commands of mixed sizes from offsets scattered over 4 MiB of DRAM into host slots 64 B apart, so that a command
// that writes past its end or into the wrong slot shows up.
std::vector<Placement> scattered_placements() {
    constexpr uint64_t SPAN = 4 * 1024 * 1024;
    std::vector<Placement> placements;
    uint64_t host_offset = 0;
    for (uint32_t i = 0; i < 48; i++) {
        const uint32_t size = SIZES[i % 5] + (i % 3) * 64;
        const uint64_t dram_offset = (i * 77ULL * 64 * 1024) % (SPAN - size) / 64 * 64;
        placements.push_back({size, dram_offset, host_offset});
        host_offset += size + 64;
    }
    return placements;
}

uint64_t host_span(const std::vector<Placement>& placements) {
    return placements.back().host_offset + placements.back().size + 64;
}

}  // namespace

// The program runs with NIU0 in stream mode, which its data path needs, and NIU1 still in NOC2AXI mode, through which
// the host reaches its L1. Its L1 data cache is off, so that it sees what the host writes there.
TEST_F(DriscTest, RunsWithNiu0InStreamMode) {
    const mover::Ctrl ctrl = read_ctrl();

    EXPECT_EQ(ctrl.niu_cfg_0_run[0] & NIU_CFG_0_NOC2AXI, 0u);
    EXPECT_EQ(ctrl.niu_cfg_0_run[1] & NIU_CFG_0_NOC2AXI, NIU_CFG_0_NOC2AXI);
    EXPECT_EQ(ctrl.csr_7c0_run & L1_DATA_CACHE_OFF, L1_DATA_CACHE_OFF);
    // Read responses come back to this coordinate: (17,12), the translated coordinate of (0,0).
    EXPECT_EQ(ctrl.noc_id_logical & 0xFFF, 0x311u);
}

// Stopping leaves the DRAM tile in NOC2AXI mode, as the rest of the software expects it.
TEST_F(DriscTest, StopRestoresNoc2AxiMode) {
    stop_program();

    EXPECT_EQ(read_ctrl().niu_cfg_0_run[0] & NIU_CFG_0_NOC2AXI, NIU_CFG_0_NOC2AXI);
}

// Only one data mover program runs on the DRISC at a time, across processes too: a second one is refused and leaves
// the first running.
TEST_F(DriscTest, SecondMoverIsRefused) {
    const DriscMover::L1Image image = DriscMover::read_elf(std::getenv(ENV_ELF));

    EXPECT_THROW(
        DriscMover(tt_device_.get(), image, done_buf_->get_noc_address().value()),
        error::UmdException<error::RuntimeError>);
    EXPECT_EQ(read_ctrl().magic, mover::MAGIC_ALIVE);
}

// 1 GiB in one command each way: W from host memory into bank 0, then R back into the cleared host buffer.
TEST_F(DriscTest, RoundTripOneGiB) {
    constexpr uint32_t SIZE = 1u << 30;
    SystemMemoryBuffer* host = nullptr;
    try {
        host = &host_buffer(SIZE);
    } catch (const std::exception& e) {
        GTEST_SKIP() << "No 1 GiB host buffer: " << e.what();
    }
    const uint64_t host_noc = host->get_noc_address().value();
    fill_pattern(host->get_va(), SIZE, SEED);

    const auto write_start = std::chrono::steady_clock::now();
    ASSERT_TRUE(run({command(mover::OP_H2D, SIZE, WRITE_DST, host_noc)}));
    const std::chrono::duration<double> write_time = std::chrono::steady_clock::now() - write_start;
    std::memset(host->get_va(), 0, SIZE);
    const auto read_start = std::chrono::steady_clock::now();
    ASSERT_TRUE(run({command(mover::OP_D2H, SIZE, WRITE_DST, host_noc)}));
    const std::chrono::duration<double> read_time = std::chrono::steady_clock::now() - read_start;

    EXPECT_EQ(find_pattern_mismatch(host->get_va(), SIZE, SEED), NO_MISMATCH);
    log_info(
        tt::LogUMD,
        "1 GiB round trip: W {:.1f} GB/s, R {:.1f} GB/s.",
        SIZE / write_time.count() / 1e9,
        SIZE / read_time.count() / 1e9);
}

class DriscCommandTest : public DriscTest, public ::testing::WithParamInterface<std::tuple<TxnCase, uint32_t>> {};

// One R command puts every byte in host memory, and nothing past its end.
TEST_P(DriscCommandTest, Read) {
    const auto& [txn, size] = GetParam();
    configure(txn.config);
    fill_dram(READ_SRC, size, SEED);
    SystemMemoryBuffer& host = host_buffer(size + 64);
    auto* data = static_cast<uint8_t*>(host.get_va());
    std::memset(data, UNTOUCHED, size + 64);

    ASSERT_TRUE(run({command(mover::OP_D2H, size, READ_SRC, host.get_noc_address().value())}));

    EXPECT_EQ(find_pattern_mismatch(data, size, SEED), NO_MISMATCH);
    EXPECT_EQ(data[size], UNTOUCHED);
}

// One W command puts every byte in DRAM, and nothing past its end. The destination is first filled with another
// pattern, so data left there by an earlier test cannot pass for this one's.
TEST_P(DriscCommandTest, Write) {
    const auto& [txn, size] = GetParam();
    configure(txn.config);
    SystemMemoryBuffer& host = host_buffer(size);
    fill_pattern(host.get_va(), size, SEED);
    fill_dram(WRITE_DST, size + 64, ~SEED);

    ASSERT_TRUE(run({command(mover::OP_H2D, size, WRITE_DST, host.get_noc_address().value())}));

    EXPECT_EQ(find_dram_mismatch(WRITE_DST, size, SEED), NO_MISMATCH);
    EXPECT_EQ(find_dram_mismatch(WRITE_DST + size, 64, ~SEED, size), NO_MISMATCH);
}

INSTANTIATE_TEST_SUITE_P(
    Drisc,
    DriscCommandTest,
    ::testing::Combine(::testing::ValuesIn(TXN_CASES), ::testing::ValuesIn(SIZES)),
    [](const auto& info) { return std::get<0>(info.param).name + "_" + std::to_string(std::get<1>(info.param)); });

class DriscQueueTest : public DriscTest, public ::testing::WithParamInterface<TxnCase> {};

// R commands queued together each land complete and in their own slot, while transactions overlap across command
// boundaries.
TEST_P(DriscQueueTest, Reads) {
    configure(GetParam().config);
    fill_dram(READ_SRC, 4 * 1024 * 1024, SEED);
    const std::vector<Placement> placements = scattered_placements();
    SystemMemoryBuffer& host = host_buffer(host_span(placements));
    auto* data = static_cast<uint8_t*>(host.get_va());
    std::memset(data, UNTOUCHED, host.get_size());
    std::vector<mover::Cmd> cmds;
    cmds.reserve(placements.size());
    for (const Placement& p : placements) {
        cmds.push_back(
            command(mover::OP_D2H, p.size, READ_SRC + p.dram_offset, host.get_noc_address().value() + p.host_offset));
    }

    ASSERT_TRUE(run(cmds));

    for (const Placement& p : placements) {
        EXPECT_EQ(find_pattern_mismatch(data + p.host_offset, p.size, SEED, p.dram_offset), NO_MISMATCH)
            << p.size << " B from DRAM offset " << p.dram_offset;
        EXPECT_EQ(data[p.host_offset + p.size], UNTOUCHED) << p.size << " B from DRAM offset " << p.dram_offset;
    }
}

// R and W commands queued in turn, which use different legs of the program's pipeline, each land complete.
TEST_P(DriscQueueTest, ReadsAndWrites) {
    configure(GetParam().config);
    constexpr uint32_t WRITE_SEED = ~SEED;
    fill_dram(READ_SRC, 4 * 1024 * 1024, SEED);
    const std::vector<Placement> placements = scattered_placements();
    SystemMemoryBuffer& host = host_buffer(host_span(placements));
    auto* data = static_cast<uint8_t*>(host.get_va());
    // Even commands write their host slot to DRAM, odd ones read DRAM into theirs.
    std::memset(data, UNTOUCHED, host.get_size());
    for (size_t i = 0; i < placements.size(); i += 2) {
        fill_pattern(data + placements[i].host_offset, placements[i].size, WRITE_SEED, placements[i].host_offset);
        fill_dram(WRITE_DST + placements[i].host_offset, placements[i].size, SEED);
    }
    std::vector<mover::Cmd> cmds;
    for (size_t i = 0; i < placements.size(); i++) {
        const Placement& p = placements[i];
        const uint64_t host_noc = host.get_noc_address().value() + p.host_offset;
        cmds.push_back(
            i % 2 == 0 ? command(mover::OP_H2D, p.size, WRITE_DST + p.host_offset, host_noc)
                       : command(mover::OP_D2H, p.size, READ_SRC + p.dram_offset, host_noc));
    }

    ASSERT_TRUE(run(cmds));

    for (size_t i = 0; i < placements.size(); i++) {
        const Placement& p = placements[i];
        if (i % 2 == 0) {
            EXPECT_EQ(find_dram_mismatch(WRITE_DST + p.host_offset, p.size, WRITE_SEED, p.host_offset), NO_MISMATCH)
                << "W of " << p.size << " B";
        } else {
            EXPECT_EQ(find_pattern_mismatch(data + p.host_offset, p.size, SEED, p.dram_offset), NO_MISMATCH)
                << "R of " << p.size << " B";
        }
    }
}

INSTANTIATE_TEST_SUITE_P(Drisc, DriscQueueTest, ::testing::ValuesIn(TXN_CASES), [](const auto& info) {
    return info.param.name;
});
