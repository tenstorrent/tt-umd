// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd/utils/lock_manager.hpp"

#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <tt-logger/tt-logger.hpp>
#include <unordered_map>

#include "tt-umd-utils/robust_mutex.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt-umd/utils/kmd_mutex.hpp"

namespace tt::umd {

namespace {

// Names of the shared memory files backing each mutex.
const std::unordered_map<MutexType, std::string> MUTEX_TYPE_TO_STRING = {
    {MutexType::ARC_MSG, "ARC_MSG"},
    {MutexType::REMOTE_ARC_MSG, "REMOTE_ARC_MSG"},
    {MutexType::NON_MMIO, "NON_MMIO"},
    {MutexType::MEM_BARRIER, "MEM_BARRIER"},
    {MutexType::CREATE_ETH_MAP, "CREATE_ETH_MAP"},
    {MutexType::CHIP_IN_USE, "CHIP_IN_USE"},
    {MutexType::PCIE_DMA, "PCIE_DMA"},
};

std::string get_mutex_name(MutexType mutex_type, int device_id, IODeviceType device_type) {
    return MUTEX_TYPE_TO_STRING.at(mutex_type) + "_" + std::to_string(device_id) + "_" +
           DeviceTypeToString.at(device_type);
}

// KMD resource lock index used for each chip specific mutex type. KMD suggests indices 0..15 for ERISC cores (see
// tt_kmd_lib.h), so UMD's own locks start above that range. Processes serialize against each other only if they agree
// on the index, so these values must never be renumbered.
const std::unordered_map<MutexType, uint8_t> MUTEX_TYPE_TO_KMD_LOCK_INDEX = {
    {MutexType::ARC_MSG, 16},
    {MutexType::REMOTE_ARC_MSG, 17},
    {MutexType::NON_MMIO, 18},
    {MutexType::MEM_BARRIER, 19},
    {MutexType::CHIP_IN_USE, 20},
    {MutexType::PCIE_DMA, 21},
};

uint8_t get_kmd_lock_index(MutexType mutex_type) {
    auto it = MUTEX_TYPE_TO_KMD_LOCK_INDEX.find(mutex_type);
    UMD_ASSERT(
        it != MUTEX_TYPE_TO_KMD_LOCK_INDEX.end(),
        error::RuntimeError,
        "Mutex " + MUTEX_TYPE_TO_STRING.at(mutex_type) + " has no KMD resource lock index assigned to it");
    return it->second;
}

// Every mutex UMD has initialized, keyed by name. Names are made from the mutex type name, combined with the device
// number for chip specific ones.
struct MutexRegistry {
    std::mutex guard;
    std::unordered_map<std::string, std::unique_ptr<MutexInterface>> mutexes;
};

// Deliberately never destroyed: a mutex outliving the registry is far less trouble than one being torn down while
// another thread still holds it, or after the logger it reports through is gone. The OS reclaims the mappings and
// file descriptors at exit anyway.
MutexRegistry& get_registry() {
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    static MutexRegistry* registry = new MutexRegistry();
    return *registry;
}

// Hands out the mutex registered under mutex_name, setting it up through create() if this process has not used it
// yet. The reference stays valid because entries are only ever added. The registry guard is held for the lookup only,
// never while taking the mutex itself.
MutexInterface& get_or_create_mutex(
    const std::string& mutex_name, const std::function<std::unique_ptr<MutexInterface>()>& create) {
    MutexRegistry& registry = get_registry();

    {
        std::lock_guard<std::mutex> guard(registry.guard);
        auto it = registry.mutexes.find(mutex_name);
        if (it != registry.mutexes.end()) {
            return *it->second;
        }
    }

    // Setting a mutex up talks to the OS - a shared memory one takes a blocking flock, a KMD one opens the device - so
    // it happens outside the registry guard. Holding the guard across it would stall every other thread that only
    // wanted to look a lock up, and looking one up is on the IO paths.
    std::unique_ptr<MutexInterface> mutex = create();
    mutex->initialize();

    std::lock_guard<std::mutex> guard(registry.guard);
    // Another thread may have set the same lock up in the meantime, in which case theirs is the one in the registry and
    // ours is dropped here. Setting the same one up twice is harmless: both backends make that safe.
    return *registry.mutexes.try_emplace(mutex_name, std::move(mutex)).first->second;
}

MutexInterface& get_robust_mutex(const std::string& mutex_name) {
    return get_or_create_mutex(mutex_name, [&]() { return std::make_unique<RobustMutex>(mutex_name); });
}

MutexInterface& get_kmd_mutex(MutexType mutex_type, int pci_device_num) {
    return get_or_create_mutex(get_mutex_name(mutex_type, pci_device_num, IODeviceType::PCIe), [&]() {
        return std::make_unique<KmdMutex>(pci_device_num, get_kmd_lock_index(mutex_type));
    });
}

MutexInterface& get_system_wide_mutex(MutexType mutex_type) {
    return get_robust_mutex(MUTEX_TYPE_TO_STRING.at(mutex_type));
}

MutexInterface& get_chip_specific_mutex(MutexType mutex_type, int device_id, IODeviceType device_type) {
    if (device_type == IODeviceType::PCIe) {
        return get_kmd_mutex(mutex_type, device_id);
    }
    return get_robust_mutex(get_mutex_name(mutex_type, device_id, device_type));
}

}  // namespace

std::string to_string(MutexType mutex_type) { return MUTEX_TYPE_TO_STRING.at(mutex_type); }

void LockManager::initialize_mutex(MutexType mutex_type) { get_system_wide_mutex(mutex_type); }

void LockManager::initialize_mutex(
    MutexType mutex_type, int device_id, IODeviceType device_type, bool kmd_lock_available) {
    if (device_type == IODeviceType::PCIe && !kmd_lock_available) {
        // Registered under the name get_kmd_mutex() would have used, which is the one every later lookup of this
        // PCIe lock goes by, so they find this lock instead of creating a KMD one.
        get_robust_mutex(get_mutex_name(mutex_type, device_id, device_type));
        return;
    }
    get_chip_specific_mutex(mutex_type, device_id, device_type);
}

std::unique_lock<MutexInterface> LockManager::acquire_mutex(MutexType mutex_type) {
    return std::unique_lock(get_system_wide_mutex(mutex_type));
}

std::unique_lock<MutexInterface> LockManager::acquire_mutex(
    MutexType mutex_type, int device_id, IODeviceType device_type) {
    return std::unique_lock(get_chip_specific_mutex(mutex_type, device_id, device_type));
}

std::unique_lock<MutexInterface> LockManager::try_acquire_mutex(
    MutexType mutex_type, int device_id, IODeviceType device_type) {
    return std::unique_lock(get_chip_specific_mutex(mutex_type, device_id, device_type), std::try_to_lock);
}

std::optional<LockOwner> LockManager::probe_mutex(MutexType mutex_type) {
    return get_system_wide_mutex(mutex_type).probe();
}

std::optional<LockOwner> LockManager::probe_mutex(MutexType mutex_type, int device_id, IODeviceType device_type) {
    return get_chip_specific_mutex(mutex_type, device_id, device_type).probe();
}

}  // namespace tt::umd
