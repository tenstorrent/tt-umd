// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>
#include <sys/wait.h>
#include <unistd.h>

#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/utils/kmd_mutex.hpp"

using namespace tt::umd;

// A KMD resource lock is held by the file descriptor that took it, which makes it fair to ask whether
// threads of one process exclude each other at all. They do, and these tests pin that down, because
// UMD hands one mutex object to every thread that needs a given lock. What arbitrates is a device wide
// bit, not the handle: an acquire fails while the lock is held, no matter who asks.

namespace {

// Test-only index, kept away from the ones UMD takes on a real device.
constexpr uint8_t TEST_KMD_LOCK_INDEX = 33;

std::optional<int> first_device() {
    std::vector<int> devices = PCIDevice::enumerate_devices();
    if (devices.empty()) {
        return std::nullopt;
    }
    return devices.front();
}

// Runs body in a forked child and returns the child's exit code, or -1 if it did not exit normally. The child always
// leaves through _exit, even if body throws, so it never returns into the test runner or runs the parent's destructors.
int run_in_child(const std::function<int()>& body) {
    pid_t pid = fork();
    if (pid == 0) {
        try {
            _exit(body());
        } catch (...) {
            _exit(2);
        }
    }
    int status = 0;
    if (pid < 0 || waitpid(pid, &status, 0) != pid || !WIFEXITED(status)) {
        return -1;
    }
    return WEXITSTATUS(status);
}

}  // namespace

// Taking the lock twice from the same handle must fail the second time. This is what makes threads of
// one process exclude each other, since they share the handle.
TEST(TestKmdMutex, SameHandleCannotAcquireTwice) {
    std::optional<int> device_num = first_device();
    if (!device_num.has_value()) {
        GTEST_SKIP() << "No /dev/tenstorrent device present";
    }

    KmdMutex mutex(*device_num, TEST_KMD_LOCK_INDEX);
    mutex.initialize();

    ASSERT_TRUE(mutex.try_lock());
    EXPECT_FALSE(mutex.try_lock()) << "The handle holding the lock acquired it a second time";
    mutex.unlock();
}

// A second handle over the same lock is what two processes look like to KMD.
TEST(TestKmdMutex, SecondHandleCannotAcquireWhileHeld) {
    std::optional<int> device_num = first_device();
    if (!device_num.has_value()) {
        GTEST_SKIP() << "No /dev/tenstorrent device present";
    }

    KmdMutex holder(*device_num, TEST_KMD_LOCK_INDEX);
    holder.initialize();
    KmdMutex contender(*device_num, TEST_KMD_LOCK_INDEX);
    contender.initialize();

    {
        std::lock_guard<KmdMutex> lock(holder);
        EXPECT_FALSE(contender.try_lock()) << "A second handle acquired a lock that was already held";
        EXPECT_TRUE(contender.is_locked_by_anyone());
    }

    EXPECT_TRUE(contender.try_lock()) << "Lock was not released";
    contender.unlock();
}

// Same again, with the second handle opened and used from another thread, since that is how UMD meets
// this lock: threads that never share a mutex object still have to serialize.
TEST(TestKmdMutex, HandleInAnotherThreadCannotAcquireWhileHeld) {
    std::optional<int> device_num = first_device();
    if (!device_num.has_value()) {
        GTEST_SKIP() << "No /dev/tenstorrent device present";
    }

    KmdMutex holder(*device_num, TEST_KMD_LOCK_INDEX);
    holder.initialize();

    // Opening the handle in the thread as well, so nothing about it is shared with the holder.
    auto try_acquire_in_thread = [&]() {
        bool acquired = false;
        std::thread thread([&]() {
            KmdMutex contender(*device_num, TEST_KMD_LOCK_INDEX);
            contender.initialize();
            acquired = contender.try_lock();
            if (acquired) {
                contender.unlock();
            }
        });
        thread.join();
        return acquired;
    };

    {
        std::lock_guard<KmdMutex> lock(holder);
        EXPECT_FALSE(try_acquire_in_thread()) << "Another thread acquired a lock this one was holding";
    }

    EXPECT_TRUE(try_acquire_in_thread()) << "Lock was not released";
}

// A forked child shares its parent's file descriptors, and KMD keeps a lock until the handle that took it is closed.
// A lock the child takes must still be given back when the child exits, while the parent keeps its own handle open.
TEST(TestKmdMutex, LockTakenInForkedChildIsReleasedWhenChildExits) {
    std::optional<int> device_num = first_device();
    if (!device_num.has_value()) {
        GTEST_SKIP() << "No /dev/tenstorrent device present";
    }

    KmdMutex mutex(*device_num, TEST_KMD_LOCK_INDEX);
    mutex.initialize();

    ASSERT_EQ(run_in_child([&]() { return mutex.try_lock() ? 0 : 1; }), 0) << "The child could not take a free lock";

    EXPECT_TRUE(mutex.try_lock()) << "The lock the child took outlived the child";
    mutex.unlock();
}

// The child never held the lock its parent holds, so unlocking in the child must leave it held.
TEST(TestKmdMutex, UnlockInForkedChildKeepsParentLock) {
    std::optional<int> device_num = first_device();
    if (!device_num.has_value()) {
        GTEST_SKIP() << "No /dev/tenstorrent device present";
    }

    KmdMutex mutex(*device_num, TEST_KMD_LOCK_INDEX);
    mutex.initialize();
    ASSERT_TRUE(mutex.try_lock());

    ASSERT_EQ(
        run_in_child([&]() {
            mutex.unlock();
            return 0;
        }),
        0);

    KmdMutex contender(*device_num, TEST_KMD_LOCK_INDEX);
    contender.initialize();
    EXPECT_FALSE(contender.try_lock()) << "The child released a lock its parent holds";
    mutex.unlock();
}
