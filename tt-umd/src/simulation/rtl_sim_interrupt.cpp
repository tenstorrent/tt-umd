// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "simulation/rtl_sim_interrupt.hpp"

#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <thread>
#include <tt-logger/tt-logger.hpp>
#include <vector>

#include "simulation/rtl_sim_channel.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd::rtl_sim_interrupt {

namespace {

constexpr std::array<int, 3> kSignals = {SIGINT, SIGTERM, SIGHUP};

// The handler's wait for the interrupt thread: a base, plus enough per channel for its bounded send
// of the exit message, as the thread tells the channels one after another.
constexpr int kHandlerWaitBaseMs = 1000;
constexpr int kHandlerWaitPerChannelMs = 200;

// The handler touches only these, so it stays async-signal-safe: plain data written before the handler
// for that signal is installed and never after, and lock-free atomics. The eventfds are kept for the
// rest of the process, as a handler may still be running on another thread when the last channel goes.
int wake_fd = -1;  // Handler to interrupt thread.
int done_fd = -1;  // Interrupt thread to handler.
// The process whose channels the interrupt thread tells, 0 while no channel is added. A child forked
// without exec inherits the handler and the eventfds, but not the thread or the channels' remotes.
std::atomic<pid_t> armed_pid{0};
static_assert(std::atomic<pid_t>::is_always_lock_free);
std::atomic<int> handler_wait_ms{kHandlerWaitBaseMs};
// Each signal's handler is installed at most once and stays for the rest of the process, passing the
// signal on while no channel is added. A handler installed later on top of ours may chain back to it,
// so taking ours out, or installing it again over that handler, would break or loop that chain.
std::array<struct sigaction, kSignals.size()> previous_actions{};
std::array<bool, kSignals.size()> installed{};

struct Registry {
    // Held by add() and remove() across starting and stopping the thread and installing the handlers. The
    // interrupt thread never takes it, so remove() can join the thread while holding it.
    std::mutex lifecycle_mutex;
    // Held by the interrupt thread while it interrupts the channels, so remove() waits for it. A signal
    // landing on a thread inside add() or remove() while it holds this delays the interrupt until the
    // handler stops waiting; that window is a few instructions.
    std::mutex channels_mutex;
    std::vector<RtlSimChannel *> channels;
    std::thread interrupt_thread;
};

// Deliberately never destroyed: a process may exit with channels still added, and a joinable thread
// destroyed at exit would terminate it.
Registry &get_registry() {
    // NOLINTNEXTLINE(cppcoreguidelines-owning-memory)
    static Registry *registry = new Registry();
    return *registry;
}

// Tells the interrupt thread that a wake is remove()'s, not a signal's.
std::atomic<bool> stopping{false};

int wait_for(size_t channel_count) {
    return kHandlerWaitBaseMs + (static_cast<int>(channel_count) * kHandlerWaitPerChannelMs);
}

void write_counter(int fd) {
    const uint64_t one = 1;
    // Can fail only if the counter would overflow, which leaves it readable anyway.
    [[maybe_unused]] const ssize_t written = write(fd, &one, sizeof(one));
}

// The handler side: wakes the interrupt thread and waits for it, bounded.
void wait_for_channels() {
    uint64_t count = 0;
    // A done left by an earlier interrupt whose handler stopped waiting must not end this wait.
    [[maybe_unused]] const ssize_t drained = read(done_fd, &count, sizeof(count));
    write_counter(wake_fd);
    pollfd done = {done_fd, POLLIN, 0};
    if (poll(&done, 1, handler_wait_ms.load()) > 0) {
        [[maybe_unused]] const ssize_t consumed = read(done_fd, &count, sizeof(count));
    }
}

size_t signal_index(int signum) {
    return static_cast<size_t>(std::find(kSignals.begin(), kSignals.end(), signum) - kSignals.begin());
}

void handle_signal(int signum, siginfo_t *info, void *context) {
    const int saved_errno = errno;
    if (getpid() == armed_pid.load()) {
        wait_for_channels();
    }

    const struct sigaction &previous = previous_actions[signal_index(signum)];
    if ((previous.sa_flags & SA_SIGINFO) != 0) {
        previous.sa_sigaction(signum, info, context);
    } else if (previous.sa_handler == SIG_DFL) {
        // The signal ends the process. Raised again under its default action, it does so with the exit
        // status the parent expects; it is delivered once this handler returns.
        sigaction(signum, &previous, nullptr);
        raise(signum);
    } else if (previous.sa_handler != SIG_IGN) {
        previous.sa_handler(signum);
    }
    errno = saved_errno;
}

void interrupt_loop() {
    while (true) {
        uint64_t count = 0;
        if (read(wake_fd, &count, sizeof(count)) < 0) {
            if (errno == EINTR) {
                continue;
            }
            log_error(tt::LogEmulationDriver, "RTL simulation interrupt thread stopped: {}", std::strerror(errno));
            return;
        }
        if (stopping.load()) {
            return;
        }
        Registry &registry = get_registry();
        size_t interrupted = 0;
        {
            std::lock_guard<std::mutex> lock(registry.channels_mutex);
            for (RtlSimChannel *channel : registry.channels) {
                channel->interrupt();
            }
            interrupted = registry.channels.size();
        }
        // Before logging: the interrupted thread may hold the logger's lock until the handler returns.
        write_counter(done_fd);
        log_info(tt::LogEmulationDriver, "Process interrupted; told {} RTL simulation remote(s) to exit.", interrupted);
    }
}

void start_interrupt_thread() {
    if (wake_fd < 0) {
        wake_fd = eventfd(0, EFD_CLOEXEC);
        done_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        UMD_ASSERT(
            wake_fd >= 0 && done_fd >= 0,
            error::RuntimeError,
            fmt::format("eventfd() failed for the RTL simulation interrupt handler: {}", std::strerror(errno)));
    }

    // A handler that woke the previous thread after it stopped must not wake this one.
    pollfd stale = {wake_fd, POLLIN, 0};
    if (poll(&stale, 1, 0) > 0) {
        uint64_t count = 0;
        [[maybe_unused]] const ssize_t drained = read(wake_fd, &count, sizeof(count));
    }

    // The thread inherits the mask, so the handler never runs on the thread it waits for.
    sigset_t blocked;
    sigset_t previous_mask;
    sigemptyset(&blocked);
    for (const int signum : kSignals) {
        sigaddset(&blocked, signum);
    }
    pthread_sigmask(SIG_BLOCK, &blocked, &previous_mask);
    stopping.store(false);
    get_registry().interrupt_thread = std::thread(interrupt_loop);
    pthread_sigmask(SIG_SETMASK, &previous_mask, nullptr);
    armed_pid.store(getpid());
}

void stop_interrupt_thread() {
    armed_pid.store(0);
    stopping.store(true);
    write_counter(wake_fd);
    get_registry().interrupt_thread.join();
}

void install_handlers() {
    for (size_t i = 0; i < kSignals.size(); i++) {
        if (installed[i]) {
            continue;
        }
        struct sigaction previous = {};
        sigaction(kSignals[i], nullptr, &previous);
        if ((previous.sa_flags & SA_SIGINFO) == 0 && previous.sa_handler == SIG_IGN) {
            continue;
        }
        previous_actions[i] = previous;
        installed[i] = true;

        struct sigaction ours = {};
        ours.sa_sigaction = handle_signal;
        // As the previous action would have: a handler chained to sees the mask it was installed with,
        // and blocking calls the signal interrupts restart or fail with EINTR as before.
        ours.sa_mask = previous.sa_mask;
        ours.sa_flags = SA_SIGINFO | (previous.sa_flags & (SA_RESTART | SA_ONSTACK));
        sigaction(kSignals[i], &ours, nullptr);
    }
}

}  // namespace

void add(RtlSimChannel &channel) {
    Registry &registry = get_registry();
    std::lock_guard<std::mutex> lifecycle_lock(registry.lifecycle_mutex);
    {
        std::lock_guard<std::mutex> lock(registry.channels_mutex);
        if (std::find(registry.channels.begin(), registry.channels.end(), &channel) != registry.channels.end()) {
            return;
        }
        registry.channels.push_back(&channel);
        handler_wait_ms.store(wait_for(registry.channels.size()));
        if (registry.channels.size() > 1) {
            return;
        }
    }
    log_debug(tt::LogEmulationDriver, "Handling SIGINT, SIGTERM and SIGHUP while RTL simulation sockets are up.");
    start_interrupt_thread();
    install_handlers();
}

void remove(RtlSimChannel &channel) {
    Registry &registry = get_registry();
    std::lock_guard<std::mutex> lifecycle_lock(registry.lifecycle_mutex);
    {
        std::lock_guard<std::mutex> lock(registry.channels_mutex);
        const auto it = std::find(registry.channels.begin(), registry.channels.end(), &channel);
        if (it == registry.channels.end()) {
            return;
        }
        registry.channels.erase(it);
        handler_wait_ms.store(wait_for(registry.channels.size()));
        if (!registry.channels.empty()) {
            return;
        }
    }
    stop_interrupt_thread();
}

}  // namespace tt::umd::rtl_sim_interrupt
