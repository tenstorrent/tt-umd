// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
#include <cstddef>
#include <map>
#include <memory>
#include <vector>

#include "tt-umd-workload/device_event_source.hpp"
#include "tt-umd/device_events/device_event_listener.hpp"
#include "tt-umd/device_events/device_event_reader.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"

namespace tt::umd {

class Cluster;

// What one ClusterDeviceEventListener::read() got from one chip.
struct ChipEventBatch {
    ChipId chip_id;          // The chip's ID in the Cluster that created the listener.
    DeviceEventBatch batch;  // As a DeviceEventReader of the chip would have returned it.
    // sources[i] is batch.events[i].source decoded for this chip.
    std::vector<EventSource> sources;
};

// Pulls the event records of a Cluster's chips through one wait, reporting each chip by its ChipId. Created by
// Cluster::create_event_listener().
//
// It behaves as the DeviceEventListener it reads through, including thread safety, with chips in place of devices
// and ChipIds in place of keys; see that class for each member.
//
// It reads through its own device handles, so it doesn't depend on the Cluster at runtime and may outlive it. Its
// chip IDs are that Cluster's, though, which a later Cluster may number differently, so stop using it together with
// that Cluster. Destroying the Cluster doesn't end a read() waiting at that point: cancel() it.
class ClusterDeviceEventListener {
public:
    std::vector<ChipEventBatch> read(size_t max_events_per_chip);
    std::vector<ChipEventBatch> read_for(size_t max_events_per_chip, std::chrono::milliseconds timeout);
    // Tells the chips that deliver firmware events apart from those that deliver only KMD's own records.
    bool is_firmware_attached(ChipId chip_id);
    void cancel() noexcept;

private:
    friend class Cluster;

    // @param listener  Keyed by ChipId.
    // @param soc_descriptors  Of every chip the listener reads.
    ClusterDeviceEventListener(
        std::unique_ptr<DeviceEventListener> listener, std::map<ChipId, SocDescriptor> soc_descriptors);

    std::vector<ChipEventBatch> to_chip_event_batches(std::vector<KeyedDeviceEventBatch> keyed_batches) const;

    std::unique_ptr<DeviceEventListener> listener_;
    // Copies, so that decoding doesn't depend on the Cluster.
    std::map<ChipId, SocDescriptor> soc_descriptors_;
};

}  // namespace tt::umd
