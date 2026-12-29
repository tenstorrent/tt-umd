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
// A simulated device has no transport, which is why it is named by IODeviceType::UNDEFINED, the type TTDevice
// reports for it. That name also keeps its locks apart from those of a PCIe device with the same number.
DeviceMutex &SimulationDeviceLocks::get_mutex(MutexType mutex_type) {
    return mutexes_.get(LockManager::get_mutex(mutex_type, device_protocol_->get_mmio_id(), IODeviceType::UNDEFINED));
}

}  // namespace tt::umd
