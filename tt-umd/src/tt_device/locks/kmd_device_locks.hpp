// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "tt-umd/tt_device/device_locks.hpp"
#include "tt_device/locks/device_mutex_registry.hpp"

namespace tt::umd {

// Locks of a local PCIe device, held in its KMD lock table, so that every process able to open the
// device serializes on them whether or not it shares /dev/shm with the others.
class KmdDeviceLocks : public DeviceLocks {
public:
    explicit KmdDeviceLocks(int pci_device_num);

    DeviceMutex &get_mutex(MutexType mutex_type) override;

private:
    int pci_device_num_;
    DeviceMutexRegistry mutexes_;
};

}  // namespace tt::umd
