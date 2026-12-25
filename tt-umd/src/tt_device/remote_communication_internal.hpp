// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

namespace tt::umd {

class TTDevice;

// Whether gateway is a chip TTSim simulates in this process. Other processes reach such a chip, or the chips behind it,
// if at all, only through this process's simulation server, never by taking its locks, so the locks guarding traffic
// through it need not exclude other processes. False for every other device, a TTSim chip whose simulator runs in
// another process included, and in a build without simulation.
bool is_simulated_in_this_process(TTDevice& gateway);

}  // namespace tt::umd
