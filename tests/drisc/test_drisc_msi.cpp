// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// MSIs raised by the device itself. An MSI is a 4 B write of the MSI data, plus the vector, to the MSI address the host
// assigned to the card: the PCIe tile sends a NOC write to an address without bit 60 up the link as a plain memory
// write to that bus address, and the host turns a write to its interrupt window into an interrupt. Each MSI must add
// exactly one interrupt to the tenstorrent line of /proc/interrupts.

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "drisc_fixture.hpp"
#include "tt-umd/types/blackhole_arc.hpp"

using namespace tt::umd;
using namespace tt::umd::drisc_test;

namespace {

// Firmware offers one vector, which the KMD's handler accepts any MSI on.
constexpr uint32_t MSI_VECTOR = 0;
constexpr int MSI_COUNT = 10;
// An acknowledged write has only left the chip. Waiting this long before counting lets each interrupt arrive first,
// and keeps MSIs from arriving close enough together to merge into one interrupt.
constexpr auto SETTLE = std::chrono::milliseconds(20);
constexpr uint8_t UNTOUCHED = 0xCD;

int64_t wait_interrupt_count_above(int64_t count, std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    int64_t now = interrupt_count();
    while (now <= count && std::chrono::steady_clock::now() < deadline) {
        now = interrupt_count();
    }
    return now;
}

}  // namespace

// ARC raises MSIs on request (firmware message SEND_PCIE_MSI), which checks the host side with no DRISC involved.
TEST(DriscArcMsi, EachMessageRaisesOneInterrupt) {
    const std::vector<int> pci_device_ids = PCIDevice::enumerate_devices();
    if (pci_device_ids.empty()) {
        GTEST_SKIP() << "No PCIe-attached Tenstorrent device.";
    }
    if (interrupt_count() < 0) {
        GTEST_SKIP() << "The KMD registered no interrupt.";
    }
    std::unique_ptr<TTDevice> tt_device = create_tt_device(pci_device_ids.at(0));
    if (tt_device->get_arch() != tt::ARCH::BLACKHOLE) {
        GTEST_SKIP() << "SEND_PCIE_MSI is a Blackhole firmware message.";
    }
    tt_device->init_device();
    const int64_t before = interrupt_count();

    for (int i = 0; i < MSI_COUNT; i++) {
        const DeviceCommandResult result = tt_device->send_device_command(
            static_cast<uint32_t>(blackhole::ArcMessageType::SEND_PCIE_MSI), {MSI_VECTOR});
        ASSERT_EQ(result.exit_code, 0u);
        std::this_thread::sleep_for(SETTLE);
    }

    EXPECT_EQ(interrupt_count() - before, MSI_COUNT);
}

// The two ways the PCIe tile can carry a raw write to host memory: the raw IOVA, untranslated, as for an MSI address;
// or the bit 60 window that the KMD maps through the tile's iATU, as for the data.
enum class HostPath { BUS_ADDRESS, NOC_WINDOW };

class DriscRawWriteTest : public DriscTest, public ::testing::WithParamInterface<std::tuple<HostPath, uint32_t>> {};

// A raw write lands in host memory as exactly 4 bytes, as an MSI must, at each offset modulo 16 and at the end of a
// 64 B line.
TEST_P(DriscRawWriteTest, LandsAsExactlyFourBytes) {
    const auto& [path, offset] = GetParam();
    constexpr size_t PAGE_SIZE = 4096;
    constexpr size_t WINDOW_START = 0x400;
    constexpr size_t WINDOW_END = 0x600;
    constexpr uint32_t VALUE = 0x1234'5678;
    SystemMemoryBuffer& page = host_buffer(PAGE_SIZE);
    std::memset(page.get_va(), UNTOUCHED, PAGE_SIZE);
    const uint64_t addr =
        path == HostPath::BUS_ADDRESS ? page.get_iova(offset) : page.get_noc_address().value() + offset;

    set_raw_write_target(addr, VALUE);
    ASSERT_TRUE(kick());
    std::this_thread::sleep_for(SETTLE);

    std::vector<uint8_t> expected(WINDOW_END - WINDOW_START, UNTOUCHED);
    std::memcpy(expected.data() + (offset - WINDOW_START), &VALUE, sizeof(VALUE));
    const auto* bytes = static_cast<const volatile uint8_t*>(page.get_va());
    std::vector<uint8_t> actual;
    for (size_t i = WINDOW_START; i < WINDOW_END; i++) {
        actual.push_back(static_cast<uint8_t>(bytes[i]));
    }
    EXPECT_EQ(actual, expected);
}

INSTANTIATE_TEST_SUITE_P(
    Drisc,
    DriscRawWriteTest,
    ::testing::Combine(
        ::testing::Values(HostPath::BUS_ADDRESS, HostPath::NOC_WINDOW),
        ::testing::Values(0x400u, 0x444u, 0x488u, 0x4CCu, 0x4FCu)),
    [](const auto& info) {
        const bool bus_address = std::get<0>(info.param) == HostPath::BUS_ADDRESS;
        return std::string(bus_address ? "BusAddress" : "NocWindow") + "_" + std::to_string(std::get<1>(info.param));
    });

// After a failure, the done count never reaches a ticket armed for the failed command. The program then raises the
// done record's wake count to the ticket and sends the ticket's raw write anyway, whether the ticket was armed before
// the failure or after it. So a host sleeping until the wake count reaches its ticket wakes, and finds the failure.
enum class Armed { BEFORE_FAILURE, AFTER_FAILURE };

class DriscFailedTicketTest : public DriscTest, public ::testing::WithParamInterface<Armed> {};

TEST_P(DriscFailedTicketTest, RaisesWakeCountAndSendsRawWrite) {
    constexpr uint32_t TICKET = 1;  // The test's first command, the bad one.
    constexpr uint32_t VALUE = 0x600D'F00D;
    constexpr uint32_t ERR_ARGS = 2;
    SystemMemoryBuffer& page = host_buffer(4096);
    std::memset(page.get_va(), UNTOUCHED, 4096);
    set_raw_write_target(page.get_iova(), VALUE);
    if (GetParam() == Armed::BEFORE_FAILURE) {
        arm_wake(TICKET);
    }

    // 100 B is not a multiple of 64.
    submit({command(mover::OP_D2H, 100, READ_SRC, page.get_noc_address().value())});
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (done_record()->status == mover::STATUS_OK && std::chrono::steady_clock::now() < deadline) {
    }
    if (GetParam() == Armed::AFTER_FAILURE) {
        arm_wake(TICKET);
    }
    ASSERT_TRUE(wait_raw_writes_acked());
    std::this_thread::sleep_for(SETTLE);

    EXPECT_EQ(done_record()->status, ERR_ARGS);
    EXPECT_EQ(done_record()->done, 0u);
    EXPECT_EQ(done_record()->wake, TICKET);
    EXPECT_EQ(*static_cast<volatile uint32_t*>(page.get_va()), VALUE);
}

INSTANTIATE_TEST_SUITE_P(
    Drisc, DriscFailedTicketTest, ::testing::Values(Armed::BEFORE_FAILURE, Armed::AFTER_FAILURE), [](const auto& info) {
        return info.param == Armed::BEFORE_FAILURE ? "BeforeFailure" : "AfterFailure";
    });

// Raw writes aimed at the MSI address from TT_UMD_MSI_ADDR and TT_UMD_MSI_DATA: the values the host wrote into the
// card's MSI capability, which only root can read (sudo setpci -s <bdf> 0x54.l 0x58.l 0x5c.w). With interrupt
// remapping they stay fixed while the KMD keeps its interrupt; without it they change when the interrupt moves to
// another CPU, so read them right before running.
class DriscMsiTest : public DriscTest {
protected:
    void SetUp() override {
        DriscTest::SetUp();
        if (IsSkipped() || HasFatalFailure()) {
            return;
        }
        const char* addr = std::getenv(ENV_MSI_ADDR);
        const char* data = std::getenv(ENV_MSI_DATA);
        if (addr == nullptr || data == nullptr) {
            GTEST_SKIP() << "Set " << ENV_MSI_ADDR << " and " << ENV_MSI_DATA << ".";
        }
        if (interrupt_count() < 0) {
            GTEST_SKIP() << "The KMD registered no interrupt.";
        }
        const uint64_t msi_addr = std::stoull(addr, nullptr, 0);
        // Outside the x86 interrupt window, the write would land in host memory.
        ASSERT_EQ(msi_addr & ~0xF'FFFFULL, 0xFEE0'0000ULL) << ENV_MSI_ADDR << " is not an x86 MSI address.";
        set_raw_write_target(msi_addr, static_cast<uint32_t>(std::stoul(data, nullptr, 0)) + MSI_VECTOR);
    }
};

TEST_F(DriscMsiTest, EachRawWriteRaisesOneInterrupt) {
    const int64_t before = interrupt_count();

    for (int i = 0; i < MSI_COUNT; i++) {
        ASSERT_TRUE(kick());
        std::this_thread::sleep_for(SETTLE);
    }

    EXPECT_EQ(interrupt_count() - before, MSI_COUNT);
}

// A waiter that arms its ticket and then submits gets no interrupt until the command is done, then exactly one, and
// by then the done record is visible.
TEST_F(DriscMsiTest, WakeTicketArmedBeforeSubmit) {
    constexpr uint32_t SIZE = 64 * 1024 * 1024;  // Long enough to see the interrupt wait for it.
    SystemMemoryBuffer& host = host_buffer(SIZE);
    const int64_t before = interrupt_count();
    arm_wake(1);
    std::this_thread::sleep_for(SETTLE);
    ASSERT_EQ(interrupt_count(), before) << "An interrupt came for a command not yet submitted.";

    submit({command(mover::OP_D2H, SIZE, READ_SRC, host.get_noc_address().value())});
    ASSERT_GT(wait_interrupt_count_above(before, std::chrono::seconds(5)), before);
    EXPECT_EQ(done_count(), 1u) << "The interrupt came before the done record.";
    ASSERT_TRUE(wait_done());
    ASSERT_TRUE(wait_raw_writes_acked());
    std::this_thread::sleep_for(SETTLE);

    EXPECT_EQ(interrupt_count(), before + 1);
}

// A waiter that arms its ticket after the command is done still gets its interrupt: the race between checking and
// arming cannot lose a wake-up.
TEST_F(DriscMsiTest, WakeTicketArmedAfterDone) {
    SystemMemoryBuffer& host = host_buffer(1024 * 1024);
    ASSERT_TRUE(run({command(mover::OP_D2H, 1024 * 1024, READ_SRC, host.get_noc_address().value())}));
    const int64_t before = interrupt_count();

    arm_wake(1);
    ASSERT_TRUE(wait_raw_writes_acked());
    std::this_thread::sleep_for(SETTLE);

    EXPECT_EQ(interrupt_count(), before + 1);
}

// A ticket on the last of a full ring of queued commands raises one interrupt for all of them.
TEST_F(DriscMsiTest, WakeTicketForLastOfQueuedCommands) {
    constexpr uint32_t SIZE = 1024 * 1024;
    SystemMemoryBuffer& host = host_buffer(mover::RING_SLOTS * SIZE);
    std::vector<mover::Cmd> cmds;
    cmds.reserve(mover::RING_SLOTS);
    for (uint32_t i = 0; i < mover::RING_SLOTS; i++) {
        cmds.push_back(
            command(mover::OP_D2H, SIZE, READ_SRC + i * SIZE, host.get_noc_address().value() + uint64_t{i} * SIZE));
    }
    const int64_t before = interrupt_count();

    submit(cmds);
    arm_wake(mover::RING_SLOTS);
    ASSERT_TRUE(wait_done());
    ASSERT_TRUE(wait_raw_writes_acked());
    std::this_thread::sleep_for(SETTLE);

    EXPECT_EQ(interrupt_count(), before + 1);
}
