// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "tt-umd/arch/wormhole_implementation.hpp"
#include "tt-umd/firmware_telemetry/arc_telemetry_reader.hpp"

namespace tt::umd {
class DeviceProtocol;

class WormholeArcTelemetryReader : public ArcTelemetryReader {
public:
    WormholeArcTelemetryReader(
        DeviceProtocol* device_protocol, const tt_xy_pair arc_core_noc0, const tt_xy_pair arc_core_noc1, NocId noc_id);

protected:
    void get_telemetry_address(NocId noc_id) override;
};

}  // namespace tt::umd
