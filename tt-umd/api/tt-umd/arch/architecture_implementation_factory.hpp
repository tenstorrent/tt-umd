// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <memory>

#include "tt-umd/arch/architecture_implementation.hpp"
#include "tt-umd/types/arch.hpp"

namespace tt::umd {

/**
 * @brief Creates the ArchitectureImplementation describing an architecture.
 *
 * @param architecture Architecture to describe.
 * @return The implementation, or nullptr if UMD has none for this architecture.
 */
std::unique_ptr<ArchitectureImplementation> create_architecture_implementation(tt::ARCH architecture);

}  // namespace tt::umd
