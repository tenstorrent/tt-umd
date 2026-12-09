// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd/soc_arch_descriptor_factory.hpp"

#include <memory>

#include "tt-umd/soc_arch_descriptor.hpp"

namespace tt::umd {

// Kept alone in this file so IP clients can replace it in their build, e.g. with a descriptor loaded
// from their SoC descriptor YAML.
std::shared_ptr<SocArchDescriptor> create_soc_arch_descriptor(tt::ARCH arch) {
    return std::make_shared<SocArchDescriptor>(arch);
}

}  // namespace tt::umd
