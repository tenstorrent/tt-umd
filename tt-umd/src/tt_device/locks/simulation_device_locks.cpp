// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device/locks/simulation_device_locks.hpp"

#include "tt-umd/tt_device/protocol/device_protocol.hpp"
#include "tt-umd/utils/lock_manager.hpp"

namespace tt::umd {

SimulationDeviceLocks::SimulationDeviceLocks(DeviceProtocol *device_protocol) : device_protocol_(device_protocol) {}

// The id is read on every call rather than once: a simulated device learns it only when its backend attaches, which
// is after its model, and so this object, is built.
// A simulated device has no KMD to hold its locks, so they are named by IODeviceType::UNDEFINED whatever transport
// TTDevice reports for it. That name also keeps them apart from those of a PCIe device with the same number.
MutexInterface &SimulationDeviceLocks::get_mutex(MutexType mutex_type) {
    return LockManager::get_mutex(mutex_type, device_protocol_->get_mmio_id(), IODeviceType::UNDEFINED);
}

}  // namespace tt::umd
