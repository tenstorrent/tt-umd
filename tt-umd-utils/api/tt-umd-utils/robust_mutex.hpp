// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <pthread.h>
#include <sys/types.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "tt-umd-utils/mutex_interface.hpp"

namespace tt::umd {

// RobustMutex is a class that provides a robust locking mechanism using POSIX shared memory mutexes.
// Robust means that it survives process crashes and can be used across multiple processes.
// Note that the implementation relies on the client not deleting underlying /dev/shm files.
// Also, if the pthread implementation changes, we can enter some weird states if one process is holding the old mutex,
// and the new one tries to initialize it with the new pthread.
class RobustMutex : public MutexInterface {
public:
    // Prefix used for shared memory files backing each mutex.
    static constexpr std::string_view SHM_FILE_PREFIX = "TT_UMD_LOCK.";

    RobustMutex(std::string_view mutex_name);
    ~RobustMutex() noexcept;

    // Does everything related to initializing the mutex, even on first time creation.
    // The initialization can fail and throw an exception. In case of failure we still want to clean up the resources.
    // For easier handling of such case, the destructor cleans up the resources if they were taken. Having this code out
    // of constructor will guarantee that the destructor is called in case of exception.
    void initialize() override;

    // Move constructor and assignment are defined so that this class can be used with c++ stl containers, like
    // unordered_map.
    RobustMutex(RobustMutex&& other) noexcept;
    RobustMutex& operator=(RobustMutex&& other) noexcept;

    // Copy constructor and assignment are not allowed.
    RobustMutex(const RobustMutex&) = delete;
    RobustMutex& operator=(const RobustMutex&) = delete;

    // Locks the mutex, blocking indefinitely.  Uses a 1-second timed attempt first so that a
    // warning can be emitted when the lock is contended before blocking without a timeout.
    void lock() override;

    // A dead owner's lock is recovered and taken, like a free one.
    bool try_lock() override;

    // Unlocks the mutex.
    void unlock() override;

    // A free lock can only be told apart from a held one by taking it, so probing takes a free lock and gives it
    // straight back. A try_lock() from elsewhere can fail during that moment. A lock whose owner died is recovered and
    // reported as free.
    std::optional<std::pair<pid_t, pid_t>> probe() override;

private:
    // A wrapper which holds the flag for whether the mutex has been initialized or not,
    // and tracks the PID of the current lock owner.
    struct pthread_mutex_wrapper {
        pthread_mutex_t mutex;
        uint64_t initialized;
        // Owner TID/PID are read without holding the mutex (see read_owner), so accesses must be atomic.
        // The wrapper lives in mmap'd shared memory and its C++ object lifetime is never started
        // (no placement-new), so std::atomic members would technically be UB. Instead we keep these as
        // plain pid_t and use the compiler's __atomic_* builtins at every access site; the builtins
        // operate on raw memory, are recognized as atomic by TSAN, and require no C++ object lifetime.
        pid_t owner_tid;  // TID of the thread holding the lock, 0 if no owner
        pid_t owner_pid;  // PID of the thread holding the lock, 0 if no owner
    };

    static_assert(
        __atomic_always_lock_free(sizeof(pid_t), nullptr),
        "owner_tid/owner_pid must be lock-free for cross-process shared-memory use");

    // Closes the mutex, doesn't remove the backing mutex file.
    void close_mutex() noexcept;

    // Opens the shared memory file and creates it if it doesn't exist.
    void open_shm_file();

    // Resizes the shared memory file to the size of the mutex wrapper.
    // Returns whether the file was resized or not.
    bool resize_shm_file();

    // Opens the mutex in the shared memory file.
    void open_pthread_mutex();

    // Gets the size of the file.
    size_t get_file_size(int fd);

    // Performs initialization for the first time pthread mutex use.
    void initialize_pthread_mutex_first_use();

    // Takes the lock if it becomes free within timeout, making a single attempt if timeout is zero. A lock whose owner
    // died is recovered and taken.
    bool try_lock_for(std::chrono::seconds timeout);

    // Sets owner TID/PID to the calling thread and annotates for TSAN.
    void record_acquisition();

    // The {pid, tid} recorded for the current owner. Read without holding the mutex, so it is a snapshot that may
    // already be stale.
    std::pair<pid_t, pid_t> read_owner() const;

    // Used for critical section needed during initialization.
    static pthread_mutex_t multithread_mutex_;

    int shm_fd_ = -1;
    pthread_mutex_wrapper* mutex_wrapper_ptr_ = nullptr;
    std::string mutex_name_;

    // How many times this object currently holds the lock for a thread in this process.
    // Used by close_mutex() to detect destruction-while-held.
    std::atomic<int> active_locks_{0};
};

}  // namespace tt::umd
