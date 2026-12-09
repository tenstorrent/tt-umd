// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "tt-umd/tt_device/device_locks.hpp"

namespace tt::umd {

class DeviceProtocol;

// Locks of a simulated device, held in shared memory since there is no KMD device behind it to hold them.
// The device is identified by its protocol's MMIO id. The protocol is borrowed and must outlive this object.
class SimulationDeviceLocks : public DeviceLocks {
public:
    explicit SimulationDeviceLocks(DeviceProtocol *device_protocol);

    MutexInterface &get_mutex(MutexType mutex_type) override;

private:
    DeviceProtocol *device_protocol_;
};

}  // namespace tt::umd
