// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <sys/types.h>  // pid_t

#include <optional>

namespace tt::umd {

// Who holds a lock, as far as its backend can tell. 0 stands for whichever of the two it cannot identify.
struct LockOwner {
    pid_t pid = 0;
    pid_t tid = 0;
};

// Common interface of UMD's cross-process locking backends, so that a lock can be guarded by whichever
// backend suits it without its users having to know which one. See docs/LOCKING.md for how the
// backends compare.
// Implementations meet the C++ Lockable requirement, so they work with std::lock_guard and
// std::unique_lock, including std::unique_lock's std::try_to_lock.
//
// What an implementation owes its callers, and what it does not:
//   - The mutex is not recursive. A thread already holding it must not take it again.
//   - Misuse is not required to be diagnosed. Taking the lock again from the thread that holds it,
//     unlocking from a thread that does not hold it, or unlocking twice, may throw, may be ignored, or
//     may block forever. Which of those happens is not part of this interface, so callers must not
//     depend on any of them. Taking the lock through std::lock_guard or std::unique_lock avoids all
//     three.
class MutexInterface {
public:
    MutexInterface() = default;
    virtual ~MutexInterface() = default;

    // Copying through a MutexInterface& would slice, and an implementation holding an OS resource
    // cannot be copied meaningfully anyway. Deleting these in the implementations does not cover an
    // assignment made through the interface, which is what callers hold.
    MutexInterface(const MutexInterface&) = delete;
    MutexInterface& operator=(const MutexInterface&) = delete;

    // Sets up the underlying OS resource. Must be called before any locking operation.
    virtual void initialize() = 0;

    virtual void lock() = 0;

    // Takes the lock if it is free and returns right away either way. Returns whether it was taken.
    virtual bool try_lock() = 0;

    virtual void unlock() = 0;

    // Reports whether the lock is held, and never leaves it held. Returns std::nullopt if it is free, otherwise its
    // owner. The answer can be stale by the time it is returned, so it is for inspecting a lock, not for deciding
    // whether to take it: try_lock() does that.
    virtual std::optional<LockOwner> probe() = 0;
};

}  // namespace tt::umd
