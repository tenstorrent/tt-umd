// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

namespace tt::umd {

class RtlSimChannel;

/**
 * The channels whose remote is told to exit if the process is interrupted. An RTL simulation or
 * emulation run serves requests until it is told to exit, so a process that dies on a signal would
 * leave it holding the simulator or emulator.
 *
 * From the first channel added, SIGINT, SIGTERM and SIGHUP are handled in front of the action they
 * had then: the handler interrupts every added channel, then the signal takes that action. A signal
 * the process ignores is left alone. The handler waits a bounded time for the channels, so an
 * interrupt never hangs on a remote. The handlers stay for the rest of the process and pass signals
 * straight on while no channel is added. A handler the process later installs over them takes over,
 * for every later channel too, unless it chains to the one it replaced. Only the process that added
 * the channels interrupts them, not a child forked from it.
 */
namespace rtl_sim_interrupt {

/** @p channel's socket is up. */
void add(RtlSimChannel &channel);

/** Once this returns, an interrupt no longer reaches @p channel. Does nothing for a channel not added. */
void remove(RtlSimChannel &channel);

}  // namespace rtl_sim_interrupt

}  // namespace tt::umd
