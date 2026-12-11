// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <memory>

#include "tt-umd/types/arch.hpp"

namespace tt::umd {

class SocArchDescriptor;

// Creates the SocArchDescriptor UMD uses for a device of the given architecture whenever the caller
// supplied none. IP clients provide their own implementation to return the descriptor of their design.
std::shared_ptr<SocArchDescriptor> create_soc_arch_descriptor(tt::ARCH arch);

}  // namespace tt::umd
