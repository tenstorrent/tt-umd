// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <string>

/**
 * Reading of what the emulator AXI command server answers to GET_CHIPLET, which tells a server that
 * models several chiplets from one that models a single chiplet.
 */
namespace tt::umd {

/**
 * True when @p reply, the data of a GET_CHIPLET reply, is a chiplet id: `k`, `m` or `q` in either
 * case and one or two digits, with blanks around it ignored. A multi-chiplet server answers with the
 * id of the selected chiplet; a single-chiplet server answers with text that is not an id.
 */
bool emu_axi_is_chiplet_id(const std::string& reply);

/**
 * True when @p error, the text of an exception the chippy emulator AXI client raised, reports a reply
 * the server sent (an error reply, or one the client could not parse), and false when it reports a
 * failed connection: nothing sent, nothing received, or no socket.
 */
bool emu_axi_is_reply_error(const std::string& error);

}  // namespace tt::umd
