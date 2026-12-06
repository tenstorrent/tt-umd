// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "tt-umd/system_memory/system_memory_buffer.hpp"

namespace tt::umd {

// Kept until consumers migrate to SystemMemoryBuffer and its header.
using SysmemBuffer = SystemMemoryBuffer;

}  // namespace tt::umd
