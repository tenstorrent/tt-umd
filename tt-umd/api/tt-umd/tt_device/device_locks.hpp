// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "tt-umd-utils/mutex_interface.hpp"
#include "tt-umd/utils/mutex_type.hpp"

namespace tt::umd {

/**
 * The locks that serialize work on one device across every thread and process using it.
 *
 * Each device model picks the backend its device can hold locks in, so a component takes the
 * device's locks from here without knowing what is behind them. Only chip specific mutex types
 * are served; system wide ones belong to no device.
 *
 * A returned mutex stays valid for the rest of the process, so a std::unique_lock on it can be
 * held for as long as the caller likes.
 */
class DeviceLocks {
public:
    virtual ~DeviceLocks() = default;

    virtual MutexInterface &get_mutex(MutexType mutex_type) = 0;
};

}  // namespace tt::umd
