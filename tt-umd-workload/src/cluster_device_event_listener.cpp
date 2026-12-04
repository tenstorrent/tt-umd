// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd-workload/cluster_device_event_listener.hpp"

#include <utility>

namespace tt::umd {

ClusterDeviceEventListener::ClusterDeviceEventListener(
    std::unique_ptr<DeviceEventListener> listener, std::map<ChipId, SocDescriptor> soc_descriptors) :
    listener_(std::move(listener)), soc_descriptors_(std::move(soc_descriptors)) {}

std::vector<ChipEventBatch> ClusterDeviceEventListener::to_chip_event_batches(
    std::vector<KeyedDeviceEventBatch> keyed_batches) const {
    std::vector<ChipEventBatch> batches;
    batches.reserve(keyed_batches.size());
    for (KeyedDeviceEventBatch& keyed_batch : keyed_batches) {
        const auto chip_id = static_cast<ChipId>(keyed_batch.key);
        const SocDescriptor& soc_descriptor = soc_descriptors_.at(chip_id);
        std::vector<EventSource> sources;
        sources.reserve(keyed_batch.batch.events.size());
        for (const DeviceEvent& event : keyed_batch.batch.events) {
            sources.push_back(decode_event_source(event.source, soc_descriptor));
        }
        batches.push_back(ChipEventBatch{chip_id, std::move(keyed_batch.batch), std::move(sources)});
    }
    return batches;
}

std::vector<ChipEventBatch> ClusterDeviceEventListener::read(size_t max_events_per_chip) {
    return to_chip_event_batches(listener_->read(max_events_per_chip));
}

std::vector<ChipEventBatch> ClusterDeviceEventListener::read_for(
    size_t max_events_per_chip, std::chrono::milliseconds timeout) {
    return to_chip_event_batches(listener_->read_for(max_events_per_chip, timeout));
}

bool ClusterDeviceEventListener::is_firmware_attached(const ChipId chip_id) {
    return listener_->is_firmware_attached(static_cast<DeviceEventKey>(chip_id));
}

void ClusterDeviceEventListener::cancel() noexcept { listener_->cancel(); }

}  // namespace tt::umd
