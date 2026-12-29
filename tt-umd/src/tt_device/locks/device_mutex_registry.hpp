// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <mutex>
#include <unordered_map>

#include "tt-umd-utils/mutex_interface.hpp"
#include "tt-umd/tt_device/device_locks.hpp"

namespace tt::umd {

// Presents LockManager's mutexes as DeviceMutexes, and owns those for the DeviceLocks handing them out.
class DeviceMutexRegistry {
public:
    // The DeviceMutex over mutex, always the same one, valid for as long as this registry. mutex must outlive it.
    DeviceMutex &get(MutexInterface &mutex) {
        std::lock_guard<std::mutex> guard(guard_);
        return mutexes_.try_emplace(&mutex, mutex).first->second;
    }

private:
    class ForwardingMutex : public DeviceMutex {
    public:
        explicit ForwardingMutex(MutexInterface &mutex) : mutex_(mutex) {}

        void lock() override { mutex_.lock(); }

        bool try_lock() override { return mutex_.try_lock(); }

        void unlock() override { mutex_.unlock(); }

    private:
        MutexInterface &mutex_;
    };

    std::mutex guard_;
    // Keyed by the mutex rather than by its type, since a simulated device's locks change once it learns its id.
    std::unordered_map<MutexInterface *, ForwardingMutex> mutexes_;
};

}  // namespace tt::umd
