// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "tt-umd/types/communication_protocol.hpp"
#include "tt-umd/utils/lock_manager.hpp"

namespace tt::umd {

// Sets up a chip specific lock for a caller that knows whether other processes can reach the device, and so have to be
// locked out as well. A shared lock is the one LockManager::initialize_mutex() sets up. A lock on a device private to
// this process, such as a chip simulated in it, serializes this process's threads only and leaves no file in /dev/shm.
// Either way the lock keeps its name, so LockManager's acquire, try-acquire and probe functions serve it unchanged.
void initialize_chip_mutex(MutexType mutex_type, int device_id, IODeviceType device_type, bool shared_across_processes);

}  // namespace tt::umd
