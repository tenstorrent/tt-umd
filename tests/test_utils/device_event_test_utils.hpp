// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
#include <cstdint>
#include <vector>

// Shared by the device event tests, which a unity build may compile into one translation unit.
namespace tt::umd::test_utils {

// Firmware's test command with its event record submessage publishes TEST records with fields the host chooses, so
// tests can drive the device event path without a real error source. The command goes in byte 0 of the message word
// and the submessage in byte 1. Mirrors tt-system-firmware's smc_msg.h and msgqueue.h.
inline constexpr uint32_t TEST_CMD_MSG = 0x91;             // TT_SMC_MSG_TEST_CMD
inline constexpr uint32_t TEST_EVENT_RECORD_SUBMSG = 0x1;  // TT_SUB_MSG_TEST_EVENT_RECORD
inline constexpr uint32_t TEST_EVENT_RECORD_MSG = TEST_CMD_MSG | (TEST_EVENT_RECORD_SUBMSG << 8);
inline constexpr uint16_t EVENT_TYPE_TEST = 0x0000;

// Fields of TEST_EVENT_RECORD_MSG (struct test_event_record_submsg), named so that callers set only the ones they
// check. Firmware publishes `repeat` records and stamps record i with data[2] = data2 + i.
struct TestEventRecordRequest {
    uint16_t source = 0;
    uint32_t repeat = 1;
    uint32_t cause = 0;
    uint32_t data0 = 0;
    uint32_t data1 = 0;
    uint32_t data2 = 0;
};

// The record type is fixed, since firmware accepts only EVENT_TYPE_TEST.
inline std::vector<uint32_t> test_event_record_args(const TestEventRecordRequest& request) {
    return {
        EVENT_TYPE_TEST | (static_cast<uint32_t>(request.source) << 16),
        request.repeat,
        request.cause,
        request.data0,
        request.data1,
        request.data2};
}

// How long a read waits for a record the test has just published.
inline constexpr auto EVENT_READ_TIMEOUT = std::chrono::milliseconds(1000);
// Long enough that a read returning well within it was ended by cancel(), not by the timeout.
inline constexpr auto CANCELLED_READ_TIMEOUT = std::chrono::seconds(30);
inline constexpr auto CANCELLED_READ_BOUND = std::chrono::seconds(10);

}  // namespace tt::umd::test_utils
