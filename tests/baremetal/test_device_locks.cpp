// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <mutex>

#include "tests/test_utils/protocol_mocks.hpp"
#include "tt-umd/types/communication_protocol.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt-umd/utils/lock_manager.hpp"
#include "tt-umd/utils/mutex_type.hpp"
#include "tt_device/locks/simulation_device_locks.hpp"

using namespace tt::umd;
using namespace tt::umd::test_utils;
using ::testing::NiceMock;
using ::testing::Return;

class SimulationDeviceLocksTest : public ::testing::Test {
protected:
    // No real device has this id, so there is no KMD device behind it, and its locks are apart from those in use.
    static constexpr int UNUSED_DEVICE_ID = 4245;

    SimulationDeviceLocksTest() { ON_CALL(protocol_, get_mmio_id()).WillByDefault(Return(UNUSED_DEVICE_ID)); }

    NiceMock<MockDeviceProtocol> protocol_;
    SimulationDeviceLocks device_locks_{&protocol_};
};

TEST_F(SimulationDeviceLocksTest, LocksWithoutAKmdDevice) {
    std::unique_lock lock(device_locks_.get_mutex(MutexType::MEM_BARRIER));
    EXPECT_TRUE(
        LockManager::probe_mutex(MutexType::MEM_BARRIER, UNUSED_DEVICE_ID, IODeviceType::UNDEFINED).has_value());

    lock.unlock();
    EXPECT_FALSE(
        LockManager::probe_mutex(MutexType::MEM_BARRIER, UNUSED_DEVICE_ID, IODeviceType::UNDEFINED).has_value());
}

TEST_F(SimulationDeviceLocksTest, SystemWideTypeThrows) {
    EXPECT_THROW(device_locks_.get_mutex(MutexType::CREATE_ETH_MAP), error::UmdException<error::RuntimeError>);
}
