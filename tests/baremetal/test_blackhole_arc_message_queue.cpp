// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <tuple>
#include <vector>

#include "tests/test_utils/protocol_mocks.hpp"
#include "tt-umd/arch/blackhole_implementation.hpp"
#include "tt-umd/tt_device/firmware/blackhole_arc_apb.hpp"
#include "tt-umd/tt_device/firmware/blackhole_arc_message_queue.hpp"
#include "tt-umd/types/blackhole_arc.hpp"

using namespace tt::umd;
using namespace tt::umd::test_utils;
using ::testing::_;
using ::testing::AnyNumber;
using ::testing::AtLeast;
using ::testing::Invoke;
using ::testing::NiceMock;
using ::testing::Return;

namespace {

// Queue layout, in words.
//
// TODO: duplicated from BlackholeArcMessageQueue's private constants, so a change there does not
// fail this file -- it just makes it probe the wrong addresses. Tracked in the Base API refactor
// notes: these belong in the blackhole namespace as named constants both sides can use.
constexpr uint32_t HEADER_LEN = 8;
constexpr uint32_t ENTRY_LEN = 8;
constexpr uint32_t REQUEST_WPTR_OFFSET = 0;
constexpr uint32_t RESPONSE_RPTR_OFFSET = 1;
constexpr uint32_t REQUEST_RPTR_OFFSET = 4;
constexpr uint32_t RESPONSE_WPTR_OFFSET = 5;

constexpr uint64_t QUEUE_BASE = 0x40000;
constexpr uint64_t QUEUE_ENTRIES = 4;
constexpr uint32_t RESPONSE_SLOTS_OFFSET = HEADER_LEN + QUEUE_ENTRIES * ENTRY_LEN;

uint64_t word_address(size_t word_offset) { return QUEUE_BASE + word_offset * sizeof(uint32_t); }

// Both dimensions the queue actually reads: the NOC each call routes over, and whether NOC
// translation is on -- together they decide which ARC core get_arc_core() returns.
using QueueParam = std::tuple<NocId, bool>;

class BlackholeArcMessageQueueTest : public ::testing::TestWithParam<QueueParam> {
protected:
    NocId noc() const { return std::get<0>(GetParam()); }

    bool noc_translation_enabled() const { return std::get<1>(GetParam()); }

    tt_xy_pair arc_core() const {
        return blackhole::get_arc_core(noc_translation_enabled(), /*use_noc1=*/noc() == NocId::NOC1);
    }

    void SetUp() override {
        // Back the protocol's data path with a plain word-addressed map, so the queue's pointer and
        // entry accesses round-trip instead of reading garbage.
        ON_CALL(protocol_, read_data(_, _, _, _, _, _))
            .WillByDefault(Invoke([this](void* dst, tt_xy_pair, uint64_t addr, size_t size, NocId, IoOrdering) {
                if (before_read_) {
                    before_read_();
                }
                auto* out = static_cast<uint32_t*>(dst);
                for (size_t i = 0; i < size / sizeof(uint32_t); i++) {
                    out[i] = memory_[addr + i * sizeof(uint32_t)];
                }
            }));
        ON_CALL(protocol_, write_data(_, _, _, _, _, _))
            .WillByDefault(Invoke([this](const void* src, tt_xy_pair, uint64_t addr, size_t size, NocId, IoOrdering) {
                const auto* in = static_cast<const uint32_t*>(src);
                for (size_t i = 0; i < size / sizeof(uint32_t); i++) {
                    memory_[addr + i * sizeof(uint32_t)] = in[i];
                }
            }));
        // The ARC tile is reachable over AXI, so APB accesses land on the BAR and never disturb the
        // data path the queue uses.
        ON_CALL(pcie_, bar_read32(blackhole::NIU_CFG_NOC0_BAR_PCIE_ADDR + blackhole::NOC_NODE_ID_OFFSET))
            .WillByDefault(Return(11));
    }

    // Stands in for the ARC firmware: publishes a response and advances the write pointer it owns,
    // so pop_response finds the queue non-empty on its first poll instead of spinning to timeout.
    void publish_response(uint32_t status, uint32_t payload, const std::vector<uint32_t>& return_values) {
        memory_[word_address(RESPONSE_WPTR_OFFSET)] = 1;
        const uint32_t response_offset = HEADER_LEN + QUEUE_ENTRIES * ENTRY_LEN;
        memory_[word_address(response_offset)] = (payload << 16) | status;
        for (size_t i = 0; i < return_values.size(); i++) {
            memory_[word_address(response_offset + 1 + i)] = return_values[i];
        }
    }

    // Sets the four queue pointers as the firmware and earlier hosts left them on the device.
    void set_pointers(uint32_t request_wptr, uint32_t request_rptr, uint32_t response_wptr, uint32_t response_rptr) {
        memory_[word_address(REQUEST_WPTR_OFFSET)] = request_wptr;
        memory_[word_address(REQUEST_RPTR_OFFSET)] = request_rptr;
        memory_[word_address(RESPONSE_WPTR_OFFSET)] = response_wptr;
        memory_[word_address(RESPONSE_RPTR_OFFSET)] = response_rptr;
    }

    // Writes a successful response carrying return_value in word 1 into a response slot, as the firmware does.
    void write_response_slot(uint32_t slot, uint32_t return_value) {
        const uint32_t slot_offset = RESPONSE_SLOTS_OFFSET + slot * ENTRY_LEN;
        memory_[word_address(slot_offset)] = 0;
        memory_[word_address(slot_offset + 1)] = return_value;
        for (uint32_t i = 2; i < ENTRY_LEN; i++) {
            memory_[word_address(slot_offset + i)] = 0;
        }
    }

    // Stands in for the ARC firmware's pass over the queue on a doorbell: it answers queued requests in order, one
    // per entry of firmware_answers_, and takes a request only while the response ring has a free slot.
    void run_firmware_pass() {
        const uint32_t pointer_range = 2 * QUEUE_ENTRIES;
        while (!firmware_answers_.empty()) {
            const uint32_t request_wptr = memory_[word_address(REQUEST_WPTR_OFFSET)];
            const uint32_t request_rptr = memory_[word_address(REQUEST_RPTR_OFFSET)];
            const uint32_t response_wptr = memory_[word_address(RESPONSE_WPTR_OFFSET)];
            const uint32_t response_rptr = memory_[word_address(RESPONSE_RPTR_OFFSET)];
            const bool request_queued = request_wptr != request_rptr;
            const bool response_ring_full =
                (response_wptr + pointer_range - response_rptr) % pointer_range == QUEUE_ENTRIES;
            if (!request_queued || response_ring_full) {
                return;
            }
            memory_[word_address(REQUEST_RPTR_OFFSET)] = (request_rptr + 1) % pointer_range;
            write_response_slot(response_wptr % QUEUE_ENTRIES, firmware_answers_.front());
            firmware_answers_.pop_front();
            memory_[word_address(RESPONSE_WPTR_OFFSET)] = (response_wptr + 1) % pointer_range;
        }
    }

    // Routes the queue's doorbell to handler, which plays the firmware.
    template <typename Handler>
    void on_doorbell(Handler handler) {
        ON_CALL(pcie_, bar_write32(blackhole::ARC_APB_BAR0_XBAR_OFFSET_START + blackhole::ARC_FW_INT_ADDR, _))
            .WillByDefault(Invoke([handler](uint32_t, uint32_t) mutable { handler(); }));
    }

    BlackholeArcMessageQueue make_queue(BlackholeArcApb& apb) {
        return BlackholeArcMessageQueue(&protocol_, &apb, QUEUE_BASE, QUEUE_ENTRIES, noc_translation_enabled());
    }

    uint32_t send(
        BlackholeArcMessageQueue& queue,
        std::vector<uint32_t>& return_values,
        const std::vector<uint32_t>& args = {},
        std::chrono::milliseconds timeout_ms = timeout::FIRMWARE_MESSAGE_TIMEOUT) {
        return queue.send_message(
            static_cast<uint32_t>(blackhole::ArcMessageType::AICLK_GO_BUSY), return_values, args, timeout_ms, noc());
    }

    NiceMock<MockDeviceProtocol> protocol_;
    NiceMock<MockPcieInterface> pcie_;
    std::map<uint64_t, uint32_t> memory_;
    // Word 1 of the responses the firmware model gives, in the order it answers requests.
    std::deque<uint32_t> firmware_answers_;
    // Runs before every device read, so the firmware model can act on wall-clock time while the host polls.
    std::function<void()> before_read_;
};

INSTANTIATE_TEST_SUITE_P(
    NocAndTranslation,
    BlackholeArcMessageQueueTest,
    ::testing::Combine(::testing::Values(NocId::NOC0, NocId::NOC1), ::testing::Bool()),
    [](const ::testing::TestParamInfo<QueueParam>& info) {
        return noc_to_str(std::get<0>(info.param)) + (std::get<1>(info.param) ? "_Translated" : "_Untranslated");
    });

TEST_P(BlackholeArcMessageQueueTest, SendMessagePushesRequestAndReturnsResponse) {
    BlackholeArcApb apb(&protocol_, &pcie_);
    auto queue = make_queue(apb);

    publish_response(/*status=*/0, /*payload=*/0x1234, /*return_values=*/{0xAA, 0xBB});

    std::vector<uint32_t> return_values;
    const uint32_t exit_code = send(queue, return_values, {0x11, 0x22});

    // The response payload lives in the high 16 bits of the first response word.
    EXPECT_EQ(exit_code, 0x1234);
    ASSERT_EQ(return_values.size(), ENTRY_LEN - 1);
    EXPECT_EQ(return_values[0], 0xAA);
    EXPECT_EQ(return_values[1], 0xBB);

    // The request landed in the first request entry, message type first and args after it.
    const uint32_t request_offset = HEADER_LEN;
    EXPECT_EQ(memory_[word_address(request_offset)], (uint32_t)blackhole::ArcMessageType::AICLK_GO_BUSY);
    EXPECT_EQ(memory_[word_address(request_offset + 1)], 0x11);
    EXPECT_EQ(memory_[word_address(request_offset + 2)], 0x22);
    // Unused argument slots are zeroed.
    EXPECT_EQ(memory_[word_address(request_offset + 3)], 0u);

    // Each side advances only the pointer it owns: the host bumps the request write pointer and the
    // response read pointer, both by one entry.
    EXPECT_EQ(memory_[word_address(REQUEST_WPTR_OFFSET)], 1u);
    EXPECT_EQ(memory_[word_address(RESPONSE_RPTR_OFFSET)], 1u);
}

// Messages with submessages carry the submessage ID in byte 1 of the first word, so the whole word
// has to reach firmware, not only the message code.
TEST_P(BlackholeArcMessageQueueTest, SendMessageKeepsTheSubmessageByte) {
    BlackholeArcApb apb(&protocol_, &pcie_);
    auto queue = make_queue(apb);

    publish_response(/*status=*/0, /*payload=*/0, /*return_values=*/{});

    std::vector<uint32_t> return_values;
    queue.send_message(0x191, return_values, {}, timeout::FIRMWARE_MESSAGE_TIMEOUT, noc());

    EXPECT_EQ(memory_[word_address(HEADER_LEN)], 0x191u);
}

TEST_P(BlackholeArcMessageQueueTest, SendMessageTriggersFirmwareInterrupt) {
    BlackholeArcApb apb(&protocol_, &pcie_);
    auto queue = make_queue(apb);

    publish_response(/*status=*/0, /*payload=*/0, /*return_values=*/{});

    EXPECT_CALL(
        pcie_,
        bar_write32(blackhole::ARC_APB_BAR0_XBAR_OFFSET_START + blackhole::ARC_FW_INT_ADDR, blackhole::ARC_FW_INT_VAL));

    std::vector<uint32_t> return_values;
    send(queue, return_values);
}

// The queue holds no NOC state: the ARC core it targets is derived per call, and with translation
// off the two NOCs really do resolve to different cores.
TEST_P(BlackholeArcMessageQueueTest, TargetsTheArcCoreForTheRequestedNoc) {
    BlackholeArcApb apb(&protocol_, &pcie_);
    auto queue = make_queue(apb);

    publish_response(/*status=*/0, /*payload=*/0, /*return_values=*/{});

    EXPECT_CALL(protocol_, read_data(_, arc_core(), _, _, noc(), _)).Times(AtLeast(1));

    std::vector<uint32_t> return_values;
    send(queue, return_values);
}

TEST_P(BlackholeArcMessageQueueTest, SendMessageRejectsMoreThanSevenArguments) {
    BlackholeArcApb apb(&protocol_, &pcie_);
    auto queue = make_queue(apb);

    std::vector<uint32_t> return_values;
    EXPECT_THROW(send(queue, return_values, std::vector<uint32_t>(8, 0)), std::exception);
}

TEST_P(BlackholeArcMessageQueueTest, SendMessageThrowsOnFirmwareErrorStatus) {
    BlackholeArcApb apb(&protocol_, &pcie_);
    auto queue = make_queue(apb);

    // 0xFF is the "message not recognized" status.
    publish_response(/*status=*/0xFF, /*payload=*/0, /*return_values=*/{});

    std::vector<uint32_t> return_values;
    EXPECT_THROW(send(queue, return_values), std::exception);
}

// The firmware answers every request in order, so a response that arrives after its caller timed out sits ahead of
// the next request's own. It must be discarded, not returned to the next caller.
TEST_P(BlackholeArcMessageQueueTest, LateResponseIsNotTakenAsTheNextRequestsResponse) {
    BlackholeArcApb apb(&protocol_, &pcie_);
    auto queue = make_queue(apb);

    // The firmware is busy until the first caller has given up; then it answers the first request and the second one
    // after it.
    firmware_answers_ = {0xAAAA, 0xBBBB};
    bool firmware_busy = true;
    on_doorbell([this, &firmware_busy] {
        if (!firmware_busy) {
            run_firmware_pass();
        }
    });

    std::vector<uint32_t> return_values;
    EXPECT_THROW(send(queue, return_values, {}, std::chrono::milliseconds(20)), std::exception);
    firmware_busy = false;

    send(queue, return_values);
    ASSERT_EQ(return_values.size(), ENTRY_LEN - 1);
    EXPECT_EQ(return_values[0], 0xBBBBu);
}

// Four requests whose callers timed out left the response ring full of unread responses, and the firmware takes no
// request while the ring is full. The next request must still be answered, and with its own response.
TEST_P(BlackholeArcMessageQueueTest, FullRingOfLateResponsesDoesNotStallTheNextRequest) {
    BlackholeArcApb apb(&protocol_, &pcie_);
    auto queue = make_queue(apb);

    set_pointers(/*request_wptr=*/4, /*request_rptr=*/4, /*response_wptr=*/4, /*response_rptr=*/0);
    for (uint32_t slot = 0; slot < QUEUE_ENTRIES; slot++) {
        write_response_slot(slot, 0xAAAA);
    }
    firmware_answers_ = {0xBBBB};
    on_doorbell([this] { run_firmware_pass(); });

    std::vector<uint32_t> return_values;
    send(queue, return_values, {}, std::chrono::milliseconds(200));
    ASSERT_EQ(return_values.size(), ENTRY_LEN - 1);
    EXPECT_EQ(return_values[0], 0xBBBBu);
}

// One request whose caller gave up is in the firmware's handler and three more are queued behind it, none answered yet.
// When the handler finishes, the firmware's pass answers those four, fills the response ring and stops before this
// request. This request must still get its own response within its timeout.
TEST_P(BlackholeArcMessageQueueTest, OwedResponsesStillBeingProducedDoNotStallTheNextRequest) {
    BlackholeArcApb apb(&protocol_, &pcie_);
    auto queue = make_queue(apb);

    set_pointers(/*request_wptr=*/4, /*request_rptr=*/1, /*response_wptr=*/0, /*response_rptr=*/0);
    firmware_answers_ = {0xAAAA, 0xAAAA, 0xAAAA, 0xBBBB};
    bool handler_in_flight = true;
    on_doorbell([this, &handler_in_flight] {
        // The pass that is running the in-flight handler goes on to the queued requests once the handler is done.
        if (handler_in_flight) {
            write_response_slot(/*slot=*/0, 0xAAAA);
            memory_[word_address(RESPONSE_WPTR_OFFSET)] = 1;
            handler_in_flight = false;
        }
        run_firmware_pass();
    });

    std::vector<uint32_t> return_values;
    send(queue, return_values, {}, std::chrono::milliseconds(200));
    ASSERT_EQ(return_values.size(), ENTRY_LEN - 1);
    EXPECT_EQ(return_values[0], 0xBBBBu);
}

// The firmware finishes an earlier request's handler late, but within this call's timeout, and then never answers this
// request. Waiting for the owed response and for this request's own share one timeout: the call gives up at about 1 s,
// not about 1.9 s as it would if each wait got a full timeout of its own.
TEST_P(BlackholeArcMessageQueueTest, OwedAndOwnResponsesShareOneTimeout) {
    BlackholeArcApb apb(&protocol_, &pcie_);
    auto queue = make_queue(apb);

    // The firmware took an earlier request whose caller gave up; its handler is still running.
    set_pointers(/*request_wptr=*/1, /*request_rptr=*/1, /*response_wptr=*/0, /*response_rptr=*/0);
    const auto start = std::chrono::steady_clock::now();
    before_read_ = [this, start] {
        const bool handler_done = std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(900);
        if (handler_done && memory_[word_address(RESPONSE_WPTR_OFFSET)] == 0) {
            write_response_slot(/*slot=*/0, 0xAAAA);
            memory_[word_address(RESPONSE_WPTR_OFFSET)] = 1;
        }
    };

    std::vector<uint32_t> return_values;
    EXPECT_THROW(send(queue, return_values, {}, std::chrono::milliseconds(1000)), std::exception);
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    EXPECT_LT(elapsed.count(), 1500);
}

// The request ring is full and the firmware never takes a request, so this request cannot be queued.
TEST_P(BlackholeArcMessageQueueTest, GivesUpWithinTheTimeoutWhenTheRequestRingStaysFull) {
    BlackholeArcApb apb(&protocol_, &pcie_);
    auto queue = make_queue(apb);

    set_pointers(/*request_wptr=*/4, /*request_rptr=*/0, /*response_wptr=*/0, /*response_rptr=*/0);

    std::vector<uint32_t> return_values;
    const auto start = std::chrono::steady_clock::now();
    EXPECT_THROW(send(queue, return_values, {}, std::chrono::milliseconds(200)), std::exception);
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    EXPECT_LT(elapsed.count(), 700);
}

// Four requests whose callers timed out are answered but unread, and four more are queued behind them with no caller
// waiting, and the firmware takes no request while the response ring is full. Both rings are full and the request write
// pointer has come round to the response read pointer, so the pointers alone look like nothing is owed, yet eight
// responses are owed; the next request must still get its own response.
TEST_P(BlackholeArcMessageQueueTest, FullRequestAndResponseRingsDoNotStallTheNextRequest) {
    BlackholeArcApb apb(&protocol_, &pcie_);
    auto queue = make_queue(apb);

    set_pointers(/*request_wptr=*/0, /*request_rptr=*/4, /*response_wptr=*/4, /*response_rptr=*/0);
    for (uint32_t slot = 0; slot < QUEUE_ENTRIES; slot++) {
        write_response_slot(slot, 0xAAAA);
    }
    firmware_answers_ = {0xAAAA, 0xAAAA, 0xAAAA, 0xAAAA, 0xBBBB};
    on_doorbell([this] { run_firmware_pass(); });

    std::vector<uint32_t> return_values;
    send(queue, return_values, {}, std::chrono::milliseconds(200));
    ASSERT_EQ(return_values.size(), ENTRY_LEN - 1);
    EXPECT_EQ(return_values[0], 0xBBBBu);
}

// One request whose caller gave up is in the firmware's handler and four more are queued behind it. When the handler
// finishes, the firmware's pass fills the response ring and stops with one owed request still queued, so more
// responses are owed than the ring holds. This request must still get its own response within its timeout.
TEST_P(BlackholeArcMessageQueueTest, MoreOwedResponsesThanTheRingHoldsDoNotStallTheNextRequest) {
    BlackholeArcApb apb(&protocol_, &pcie_);
    auto queue = make_queue(apb);

    set_pointers(/*request_wptr=*/5, /*request_rptr=*/1, /*response_wptr=*/0, /*response_rptr=*/0);
    firmware_answers_ = {0xAAAA, 0xAAAA, 0xAAAA, 0xAAAA, 0xBBBB};
    bool handler_in_flight = true;
    const auto start = std::chrono::steady_clock::now();
    // The handler finishes on its own shortly after the call starts, and its pass goes on to the queued requests.
    before_read_ = [this, start, &handler_in_flight] {
        if (handler_in_flight && std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(20)) {
            handler_in_flight = false;
            write_response_slot(/*slot=*/0, 0xAAAA);
            memory_[word_address(RESPONSE_WPTR_OFFSET)] = 1;
            run_firmware_pass();
        }
    };
    // Later passes run on doorbells; a doorbell while the handler runs adds nothing to the pass already under way.
    on_doorbell([this, &handler_in_flight] {
        if (!handler_in_flight) {
            run_firmware_pass();
        }
    });

    std::vector<uint32_t> return_values;
    send(queue, return_values);
    ASSERT_EQ(return_values.size(), ENTRY_LEN - 1);
    EXPECT_EQ(return_values[0], 0xBBBBu);
}

// Three late responses sit at pointers 6, 7 and 0, across the wrap of the pointers' 2 * entries range. All three must
// be discarded and the read pointer left where this request's response lands.
TEST_P(BlackholeArcMessageQueueTest, LateResponsesAcrossThePointerWrapAreDiscarded) {
    BlackholeArcApb apb(&protocol_, &pcie_);
    auto queue = make_queue(apb);

    set_pointers(/*request_wptr=*/1, /*request_rptr=*/1, /*response_wptr=*/1, /*response_rptr=*/6);
    write_response_slot(/*slot=*/2, 0xAAAA);
    write_response_slot(/*slot=*/3, 0xAAAA);
    write_response_slot(/*slot=*/0, 0xAAAA);
    firmware_answers_ = {0xBBBB};
    on_doorbell([this] { run_firmware_pass(); });

    std::vector<uint32_t> return_values;
    send(queue, return_values, {}, std::chrono::milliseconds(200));
    ASSERT_EQ(return_values.size(), ENTRY_LEN - 1);
    EXPECT_EQ(return_values[0], 0xBBBBu);
}

// The firmware took an earlier request whose handler never finishes, so the owed response never arrives. Here the wait
// for the owed response is the one that expires, while in OwedAndOwnResponsesShareOneTimeout that response arrives. The
// call still gives up within its own timeout.
TEST_P(BlackholeArcMessageQueueTest, GivesUpWithinTheTimeoutWhenAnOwedResponseNeverArrives) {
    BlackholeArcApb apb(&protocol_, &pcie_);
    auto queue = make_queue(apb);

    set_pointers(/*request_wptr=*/1, /*request_rptr=*/1, /*response_wptr=*/0, /*response_rptr=*/0);

    std::vector<uint32_t> return_values;
    const auto start = std::chrono::steady_clock::now();
    EXPECT_THROW(send(queue, return_values, {}, std::chrono::milliseconds(200)), std::exception);
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    EXPECT_LT(elapsed.count(), 700);
}

// A timeout of 0 waits for as long as the firmware takes to answer.
TEST_P(BlackholeArcMessageQueueTest, ZeroTimeoutWaitsUntilTheResponseArrives) {
    BlackholeArcApb apb(&protocol_, &pcie_);
    auto queue = make_queue(apb);

    firmware_answers_ = {0xBBBB};
    const auto start = std::chrono::steady_clock::now();
    before_read_ = [this, start] {
        if (std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(50)) {
            run_firmware_pass();
        }
    };

    std::vector<uint32_t> return_values;
    send(queue, return_values, {}, std::chrono::milliseconds(0));
    ASSERT_EQ(return_values.size(), ENTRY_LEN - 1);
    EXPECT_EQ(return_values[0], 0xBBBBu);
}

// The queue descriptor is read from ARC scratch and decoded into a base address and entry count.
TEST_P(BlackholeArcMessageQueueTest, FactoryDecodesTheQueueDescriptor) {
    BlackholeArcApb apb(&protocol_, &pcie_);

    constexpr uint32_t CONTROL_BLOCK_ADDR = 0x50000;
    constexpr uint32_t FIRST_QUEUE_BASE = 0x60000;
    constexpr uint32_t ENTRIES_PER_QUEUE = 8;

    // SCRATCH_RAM_11 holds the address of the descriptor; the descriptor packs the first queue's
    // address in the low 32 bits and the entry count in the next 8.
    // The routing probe also reads a BAR register; only the scratch read is of interest here.
    EXPECT_CALL(pcie_, bar_read32(_)).Times(AnyNumber());
    EXPECT_CALL(pcie_, bar_read32(blackhole::ARC_APB_BAR0_XBAR_OFFSET_START + blackhole::SCRATCH_RAM_11))
        .WillOnce(Return(CONTROL_BLOCK_ADDR));
    memory_[CONTROL_BLOCK_ADDR] = FIRST_QUEUE_BASE;
    memory_[CONTROL_BLOCK_ADDR + sizeof(uint32_t)] = ENTRIES_PER_QUEUE;

    auto queue = BlackholeArcMessageQueue::get_blackhole_arc_message_queue(
        &protocol_, &apb, noc_translation_enabled(), BlackholeArcMessageQueueIndex::APPLICATION, noc());
    ASSERT_NE(queue, nullptr);

    // Queue N starts after N whole queues: each is a header plus a request and a response ring.
    const uint32_t queue_size =
        2 * ENTRIES_PER_QUEUE * blackhole::ARC_QUEUE_ENTRY_SIZE + blackhole::ARC_MSG_QUEUE_HEADER_SIZE;
    const uint64_t expected_base = FIRST_QUEUE_BASE + BlackholeArcMessageQueueIndex::APPLICATION * queue_size;

    // Reading the request write pointer must land at the start of the selected queue. The queue
    // makes several other reads while sending; only the pointer read is of interest here.
    EXPECT_CALL(protocol_, read_data(_, _, _, _, _, _)).Times(AnyNumber());
    EXPECT_CALL(protocol_, read_data(_, _, expected_base, sizeof(uint32_t), _, _)).Times(AtLeast(1));

    // Publish a response at the selected queue so pop_response returns immediately.
    memory_[expected_base + RESPONSE_WPTR_OFFSET * sizeof(uint32_t)] = 1;

    std::vector<uint32_t> return_values;
    queue->send_message(
        static_cast<uint32_t>(blackhole::ArcMessageType::AICLK_GO_BUSY),
        return_values,
        {},
        timeout::FIRMWARE_MESSAGE_TIMEOUT,
        noc());
}

}  // namespace
