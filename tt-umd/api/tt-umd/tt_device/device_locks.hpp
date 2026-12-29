// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "tt-umd/utils/mutex_type.hpp"

namespace tt::umd {

/**
 * A lock on one device.
 *
 * Meets the C++ Lockable requirements, so it works with std::unique_lock and std::lock_guard. It is
 * not recursive, and has to be unlocked by the thread that locked it.
 */
class DeviceMutex {
public:
    virtual ~DeviceMutex() = default;

    virtual void lock() = 0;

    // Takes the lock if it is free and returns right away either way. Returns whether it was taken.
    virtual bool try_lock() = 0;

    virtual void unlock() = 0;
};

/**
 * The locks that serialize work on one device.
 *
 * Each device model picks the backend its device can hold locks in, so a component takes the
 * device's locks from here without knowing what is behind them. All locking of a device has to go
 * through here: a lock taken some other way may be a different one, and would not exclude these.
 *
 * Whether a lock excludes other threads only, or other processes too, is the implementation's
 * choice. Deployments where several processes drive the same device (scale-out, fabric,
 * multi-host) need process-level locks.
 *
 * A returned mutex is valid for as long as these DeviceLocks, so a std::unique_lock on it must not
 * outlive the device.
 */
class DeviceLocks {
public:
    virtual ~DeviceLocks() = default;

    /**
     * Returns the device's lock of the given type, ready to use. Setting it up is the implementation's job.
     *
     * Every implementation serves CHIP_IN_USE and MEM_BARRIER, which the workload layer takes. The
     * other types are needed only by the UMD component that takes them: ARC_MSG and REMOTE_ARC_MSG
     * by the device firmware, NON_MMIO by RemoteCommunication, PCIE_DMA by the PCIe protocol.
     *
     * Throws for a type the implementation does not serve. That includes every type that is only
     * system wide, such as CREATE_ETH_MAP, since it belongs to no device.
     */
    virtual DeviceMutex &get_mutex(MutexType mutex_type) = 0;
};

}  // namespace tt::umd
