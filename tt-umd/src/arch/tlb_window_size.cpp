// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "arch/tlb_window_size.hpp"

#include <fmt/format.h>

#include <algorithm>
#include <vector>

#include "tt-umd/arch/architecture_tlbs.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

size_t fit_tlb_window_size(const tt::ARCH arch, size_t size) {
    if (size == 0) {
        return 0;
    }
    // A window reaches its full size from any base address, so only the size decides. Size classes are
    // ordered smallest first, so the first fit is the smallest.
    const std::vector<TlbSizeClass>& size_classes = get_architecture_tlbs(arch).size_classes;
    auto size_class = std::find_if(size_classes.begin(), size_classes.end(), [size](const TlbSizeClass& candidate) {
        return candidate.size >= size;
    });
    UMD_ASSERT(
        size_class != size_classes.end(),
        error::RuntimeError,
        fmt::format(
            "Requested I/O window of {} bytes is larger than the largest window {} provides ({} bytes).",
            size,
            arch_to_str(arch),
            size_classes.back().size));
    return size_class->size;
}

}  // namespace tt::umd
