// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device/locks/kmd_device_locks.hpp"

#include "tt-umd/utils/lock_manager.hpp"

namespace tt::umd {

KmdDeviceLocks::KmdDeviceLocks(int pci_device_num) : pci_device_num_(pci_device_num) {}

// Taken from LockManager's registry, so that this and LockManager's own callers share one KMD handle per lock.
DeviceMutex &KmdDeviceLocks::get_mutex(MutexType mutex_type) {
    return mutexes_.get(LockManager::get_mutex(mutex_type, pci_device_num_, IODeviceType::PCIe));
}

}  // namespace tt::umd
