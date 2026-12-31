// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <sys/types.h>

#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "tt-umd-utils/mutex_interface.hpp"
#include "tt-umd/types/communication_protocol.hpp"

namespace tt::umd {

enum class MutexType {
    // Used to serialize communication with the ARC.
    ARC_MSG,
    // Used to serialize communication with the remote ARC over ethernet.
    REMOTE_ARC_MSG,
    // Used to serialize non-MMIO operations over ethernet.
    NON_MMIO,
    // Used to serialize memory barrier operations.
    MEM_BARRIER,
    // Used for calling CEM tool.
    CREATE_ETH_MAP,
    // Used for guarding against multiple users initializing the same chip.
    CHIP_IN_USE,
    // Used for guarding PCIe DMA operations against concurrent access from multiple processes.
    PCIE_DMA,
};

// Name of a mutex type, for logging and diagnostics.
std::string to_string(MutexType mutex_type);

// The locks handed out here are process wide, and the underlying ones system wide, so LockManager holds them in a
// single registry for the whole process rather than one per owner. A lock is set up the first time it is used, and
// lives until the process exits.
// The registry exists for performance: setting a lock up talks to the OS (opening a shared memory file or the KMD
// device), so it is done once per lock and kept, rather than on every lock and unlock.
// It also bounds how many locks a process can have open at a time. A lock that is set up may hold a file descriptor for
// as long as it lives, so a registry per owner meant the same lock was opened once per chip, per device and per
// cluster, and a process working with many chips could run itself out of descriptors.
// Locks are only ever added to the registry, never removed, and that is what makes the returned
// std::unique_lock<MutexInterface> safe to hold for as long as the caller likes: the mutex it refers to stays where it
// is for the lifetime of the process. Anything that removed locks again would leave every outstanding one dangling.
//
// Chip specific locks on a PCIe device are backed by a KMD resource lock, so that processes which share the device but
// not /dev/shm still serialize against each other. Everything else - system wide locks and locks on a JTAG device - is
// backed by RobustMutex, since a KMD resource lock exists only per local PCIe device.
class LockManager {
public:
    LockManager() = delete;

    // Mutex types that are initialized per chip (combined with device_id + device_type).
    inline static const std::vector<MutexType> CHIP_SPECIFIC_MUTEX_TYPES = {
        MutexType::ARC_MSG,
        MutexType::REMOTE_ARC_MSG,
        MutexType::NON_MMIO,
        MutexType::MEM_BARRIER,
        MutexType::CHIP_IN_USE,
        MutexType::PCIE_DMA,
    };

    // Mutex types that are initialized system-wide (no device_id).
    inline static const std::vector<MutexType> SYSTEM_WIDE_MUTEX_TYPES = {
        MutexType::ARC_MSG,
        MutexType::CREATE_ETH_MAP,
    };

    // Every function below sets the lock up on first use, so initialize_mutex() is needed only to pay that cost ahead
    // of time, or to choose a chip specific lock's backend.

    // This set of functions is used to manage mutexes which are system wide and not chip specific.
    static void initialize_mutex(MutexType mutex_type);
    [[nodiscard]] static std::unique_lock<MutexInterface> acquire_mutex(MutexType mutex_type);

    // This set of functions is used to manage mutexes which are chip specific.
    //
    // kmd_lock_available says whether the device has a KMD lock table to take the lock through. A silicon
    // PCIe device does, and gets a KMD resource lock; passing false selects a shared memory lock instead,
    // for a device that presents a PCIe surface with no KMD device behind it. That choice holds only if it is made
    // before the lock's first use, which would otherwise have set up a KMD lock.
    // The device type alone does not settle it: a simulated device reports IODeviceType::PCIe too.
    // Either way the lock keeps one name, so acquire_mutex() below is unaffected by the choice.
    static void initialize_mutex(
        MutexType mutex_type, int device_id, IODeviceType device_type, bool kmd_lock_available = true);
    [[nodiscard]] static std::unique_lock<MutexInterface> acquire_mutex(
        MutexType mutex_type, int device_id, IODeviceType device_type);

    // Takes the lock if it is free and returns right away either way. The returned lock owns the
    // mutex only if it was acquired, which the caller checks with owns_lock().
    [[nodiscard]] static std::unique_lock<MutexInterface> try_acquire_mutex(
        MutexType mutex_type, int device_id, IODeviceType device_type);

    // Reports whether a mutex is currently held, as MutexInterface::probe() does.
    static std::optional<LockOwner> probe_mutex(MutexType mutex_type);
    static std::optional<LockOwner> probe_mutex(MutexType mutex_type, int device_id, IODeviceType device_type);
};

}  // namespace tt::umd
