// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <filesystem>
#include <string>

#include "tt-umd/simulation/simulator_paths.hpp"
#include "tt-umd/types/arch.hpp"

namespace tt::umd {

// The simulator's soc_descriptor.yaml when it ships one, else empty. A libttsim image of Wormhole or
// Blackhole needs none: it is then described by its architecture's built-in SoC descriptor.
inline std::string find_simulator_soc_descriptor_path(const std::filesystem::path& simulator_path) {
    std::string soc_descriptor_path = get_simulator_soc_descriptor_path(simulator_path);
    return std::filesystem::exists(soc_descriptor_path) ? soc_descriptor_path : "";
}

// The simulator's architecture: declared by its soc_descriptor.yaml when it ships one, else read from
// the PCI device id its libttsim image reports, the way KMD tells silicon apart. The first call for an
// image without a descriptor has to come before any simulator is brought up in this process: it starts
// and stops the image to read its config space, and the answer is cached for later calls.
// Throws error::RuntimeError if that first call comes after a simulator is already running, if an RTL
// simulator ships no descriptor, or if the image's device id has no built-in SoC descriptor.
tt::ARCH get_simulator_arch(const std::filesystem::path& simulator_path);

}  // namespace tt::umd
