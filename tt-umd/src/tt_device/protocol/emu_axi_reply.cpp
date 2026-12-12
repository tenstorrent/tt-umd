// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device/protocol/emu_axi_reply.hpp"

#include <algorithm>
#include <cctype>

namespace tt::umd {

bool emu_axi_is_chiplet_id(const std::string& reply) {
    const auto first = reply.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return false;
    }
    const std::string id = reply.substr(first, reply.find_last_not_of(" \t\r\n") - first + 1);
    if (id.size() < 2 || id.size() > 3) {
        return false;
    }
    const char kind = static_cast<char>(std::tolower(static_cast<unsigned char>(id.front())));
    if (kind != 'k' && kind != 'm' && kind != 'q') {
        return false;
    }
    return std::all_of(id.begin() + 1, id.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
}

// The prefixes chippy's EmuAxiTransport puts on a reply it received and rejected. Every other error
// it raises is a failed send or receive.
bool emu_axi_is_reply_error(const std::string& error) {
    for (const char* prefix : {"Error response from server:", "Invalid response format:"}) {
        if (error.rfind(prefix, 0) == 0) {
            return true;
        }
    }
    return false;
}

}  // namespace tt::umd
