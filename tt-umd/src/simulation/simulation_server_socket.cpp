// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "simulation/simulation_server_socket.hpp"

#include <fcntl.h>
#include <fmt/format.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <asio.hpp>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tt-logger/tt-logger.hpp>
#include <vector>

#include "simulation/simulation_server_transport.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

namespace {

using stream_protocol = asio::local::stream_protocol;

// Builds an endpoint for a pathname socket, throwing if the path is too long for sockaddr_un.
// asio's endpoint(path) would itself throw on overflow, but with a less actionable message.
stream_protocol::endpoint make_endpoint(const std::filesystem::path& path) {
    if (path.string().size() >= sizeof(sockaddr_un::sun_path)) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format(
                "Simulation server socket path is too long ({} >= {}): {}",
                path.string().size(),
                sizeof(sockaddr_un::sun_path),
                path.string()));
    }
    return stream_protocol::endpoint(path.string());
}

// Creates dir owner-only (0700) whatever the umask. mkdir itself applies the mode, so no other user
// can reach the directory at any point. Returns false, leaving dir as it is, if it already exists;
// throws on any other failure.
bool create_owner_only_directory(const std::filesystem::path& dir) {
    if (::mkdir(dir.c_str(), S_IRWXU) != 0) {
        const int mkdir_errno = errno;
        UMD_ASSERT(
            mkdir_errno == EEXIST,
            error::RuntimeError,
            fmt::format(
                "Failed to create simulation server directory {}: {}", dir.string(), std::strerror(mkdir_errno)));
        return false;
    }
    // mkdir's mode is narrowed by the umask; chmod's is not, so this pins exactly 0700.
    if (::chmod(dir.c_str(), S_IRWXU) != 0) {
        const int chmod_errno = errno;
        ::rmdir(dir.c_str());
        UMD_THROW(
            error::RuntimeError,
            fmt::format(
                "Failed to set permissions on simulation server directory {}: {}",
                dir.string(),
                std::strerror(chmod_errno)));
    }
    return true;
}

// Naming convention for a server directory: <temp>/tt-umd-sim-server-<index>. Kept here so the
// prefix lives in one place, shared by allocate/list/parse below.
constexpr std::string_view kServerDirPrefix = "tt-umd-sim-server-";
// Backstop on the index search in allocate_server_directory(); far above any real server count.
constexpr int kMaxServerIndex = 4096;
// The file inside a server directory whose flock is its owner's claim.
constexpr std::string_view kClaimFileName = "server.lock";

// The resolved path of directory when it is one allocate_server_directory() could have made: our
// naming convention AND directly under the system temp dir. A caller may bind a socket at an
// arbitrary path that happens to match the naming (e.g. ~/tt-umd-sim-server-0/foo.sock), and that
// is no server directory to claim or remove. Both sides are resolved first, so any spelling of a
// server directory (a trailing slash in TMPDIR, a "." component, a symlink) is recognized as one.
std::optional<std::filesystem::path> resolve_server_directory(const std::filesystem::path& directory) {
    std::error_code ec;
    const std::filesystem::path temp = std::filesystem::temp_directory_path(ec);
    if (ec) {
        return std::nullopt;
    }
    const std::filesystem::path resolved_temp = std::filesystem::weakly_canonical(temp, ec);
    if (ec) {
        return std::nullopt;
    }
    std::filesystem::path resolved = std::filesystem::weakly_canonical(directory, ec);
    if (ec || resolved.parent_path() != resolved_temp ||
        !SimulationServerSocket::server_index_from_directory_path(resolved).has_value()) {
        return std::nullopt;
    }
    return resolved;
}

// Whether fd is still the file at path. A claim file can be unlinked (clean shutdown, a sweep) or
// replaced between open() and flock(), and a lock on an orphaned file claims nothing.
bool refers_to(int fd, const std::filesystem::path& path) {
    struct stat opened = {};
    struct stat named = {};
    return ::fstat(fd, &opened) == 0 && ::lstat(path.c_str(), &named) == 0 && opened.st_dev == named.st_dev &&
           opened.st_ino == named.st_ino;
}

struct ClaimAttempt {
    enum class Status { Taken, HeldElsewhere, Missing, Failed };
    Status status;
    int fd = -1;    // Taken only: the locked claim file
    int error = 0;  // Failed only: errno
};

// Takes the exclusive flock on a server directory's claim file without waiting, creating the file
// first when asked to. HeldElsewhere means a live process holds it -- this one included, since a
// second open is a separate lock owner. Missing means the claim file, or the directory itself, is
// not there.
ClaimAttempt try_take_claim(const std::filesystem::path& directory, bool create) {
    const std::filesystem::path claim_path = directory / kClaimFileName;
    while (true) {
        // O_CLOEXEC so an exec'd child (an RTL host's simulator) never inherits the claim and keeps
        // a dead owner's directory looking alive; a plain fork keeps it, which is how a detached
        // sim_server host takes over the directory its parent allocated. O_NOFOLLOW and O_NONBLOCK
        // because a directory an older UMD made may still be writable by others: a planted symlink
        // must not redirect the open, and a planted FIFO must not block it forever. Owner-only, so
        // no other user can open the claim file and hold it.
        const int fd = ::open(
            claim_path.c_str(),
            O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | (create ? O_CREAT : 0),
            S_IRUSR | S_IWUSR);
        if (fd < 0) {
            const int error = errno;
            return {error == ENOENT ? ClaimAttempt::Status::Missing : ClaimAttempt::Status::Failed, -1, error};
        }
        // open's mode is narrowed by the umask; fchmod's is not, so this pins exactly 0600. A claim
        // file its owner cannot read could never be reopened, leaving its directory unsweepable.
        if (create && ::fchmod(fd, S_IRUSR | S_IWUSR) != 0) {
            const int error = errno;
            ::close(fd);
            return {ClaimAttempt::Status::Failed, -1, error};
        }
        if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
            const int error = errno;
            ::close(fd);
            return {
                error == EWOULDBLOCK ? ClaimAttempt::Status::HeldElsewhere : ClaimAttempt::Status::Failed, -1, error};
        }
        if (refers_to(fd, claim_path)) {
            return {ClaimAttempt::Status::Taken, fd, 0};
        }
        // Locked a claim file that was unlinked or replaced after open(): look again.
        ::close(fd);
    }
}

// A claim this process holds, as its open claim file. A claim is released only by closing that
// fd, never by LOCK_UN: the lock belongs to the open file description, which a forked child shares,
// and must stay held for a detached sim_server host that serves on after its parent exits. Exit
// releases whatever is left.
struct HeldClaim {
    int fd;
    // Set once a caller other than the one that took it relies on it (another socket hosting in the
    // directory), so the attempt that took it no longer gives it back if it fails.
    bool shared;
};

struct HeldClaims {
    std::mutex mutex;
    std::vector<HeldClaim> held;
};

HeldClaims& held_claims() {
    static HeldClaims claims;
    return claims;
}

// This process's claim on directory, or the end of claims.held. Caller holds claims.mutex.
std::vector<HeldClaim>::iterator find_held_claim(HeldClaims& claims, const std::filesystem::path& directory) {
    const std::filesystem::path claim_path = directory / kClaimFileName;
    return std::find_if(claims.held.begin(), claims.held.end(), [&claim_path](const HeldClaim& claim) {
        return refers_to(claim.fd, claim_path);
    });
}

struct Hold {
    enum class Status {
        AlreadyHeld,    // this process held the claim before the call
        TakenNow,       // the call took it
        HeldElsewhere,  // another live process holds it
        Missing,        // the directory went away (a sweep removed it) before it was taken
    };
    Status status;
    int fd = -1;  // TakenNow only: the claim file, which give_back_claim() takes
};

// Makes sure this process holds directory's claim, taking it when no live process does. Throws when
// the claim can be neither taken nor found held.
Hold hold_claim(const std::filesystem::path& directory) {
    HeldClaims& claims = held_claims();
    std::lock_guard<std::mutex> lock(claims.mutex);
    if (const auto held = find_held_claim(claims, directory); held != claims.held.end()) {
        held->shared = true;
        return {Hold::Status::AlreadyHeld};
    }
    const ClaimAttempt claim = try_take_claim(directory, /*create=*/true);
    switch (claim.status) {
        case ClaimAttempt::Status::Taken:
            claims.held.push_back({claim.fd, /*shared=*/false});
            return {Hold::Status::TakenNow, claim.fd};
        case ClaimAttempt::Status::HeldElsewhere:
            return {Hold::Status::HeldElsewhere};
        case ClaimAttempt::Status::Missing:
            return {Hold::Status::Missing};
        case ClaimAttempt::Status::Failed:
            break;
    }
    UMD_THROW(
        error::RuntimeError,
        fmt::format(
            "Failed to claim simulation server directory {}: {}", directory.string(), std::strerror(claim.error)));
}

// Releases this process's claim on directory and removes the directory, once nothing but the claim
// file is left in it; a multi-chip host keeps both until its last socket is torn down. The claim
// file goes while still locked, so a sweep in between finds an unclaimed directory with no socket,
// which it keeps.
void release_claim(const std::filesystem::path& directory) {
    HeldClaims& claims = held_claims();
    std::lock_guard<std::mutex> lock(claims.mutex);
    const auto held = find_held_claim(claims, directory);
    if (held == claims.held.end()) {
        return;
    }
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(directory, ec)) {
        if (entry.path().filename() != kClaimFileName) {
            return;
        }
    }
    std::filesystem::remove(directory / kClaimFileName, ec);
    std::filesystem::remove(directory, ec);
    ::close(held->fd);
    claims.held.erase(held);
}

// Gives back a claim that hold_claim() took for an attempt to host that then failed, so the process
// does not keep a directory it does not serve in. Kept once shared: another caller relies on it.
// The claim file stays, free, so the next sweep can judge the directory; a directory with neither a
// claim file nor a socket would read as one still being allocated and never be swept.
void give_back_claim(int fd) {
    HeldClaims& claims = held_claims();
    std::lock_guard<std::mutex> lock(claims.mutex);
    const auto held =
        std::find_if(claims.held.begin(), claims.held.end(), [fd](const HeldClaim& claim) { return claim.fd == fd; });
    if (held == claims.held.end() || held->shared) {
        return;
    }
    ::close(held->fd);
    claims.held.erase(held);
}

bool has_live_socket(const std::map<ChipId, std::filesystem::path>& sockets) {
    return std::any_of(sockets.begin(), sockets.end(), [](const auto& socket) {
        return SimulationServerSocket::is_live(socket.second);
    });
}

// Best-effort and quiet when removal fails: the sweep runs on every scan, so a directory that cannot
// be removed would otherwise be reported each time.
SimulationServerSocket::SweepResult unremovable(const std::filesystem::path& path, const std::error_code& ec) {
    log_debug(LogUMD, "Could not remove {}: {}", path.string(), ec.message());
    return SimulationServerSocket::SweepResult::Unremovable;
}

// Removes a server directory whose claim the caller holds. The claim file guards the directory only
// while its name exists, so it goes last: a host that creates a fresh claim file after that leaves
// the directory non-empty, and it is kept for that host.
SimulationServerSocket::SweepResult remove_claimed_server_directory(const std::filesystem::path& directory) {
    std::error_code ec;
    std::vector<std::filesystem::path> entries;
    for (std::filesystem::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().filename() != kClaimFileName) {
            entries.push_back(it->path());
        }
    }
    if (ec) {
        return unremovable(directory, ec);
    }
    for (const std::filesystem::path& entry : entries) {
        std::filesystem::remove_all(entry, ec);
        if (ec) {
            return unremovable(entry, ec);
        }
    }
    std::filesystem::remove(directory / kClaimFileName, ec);
    if (ec) {
        return unremovable(directory / kClaimFileName, ec);
    }
    std::filesystem::remove(directory, ec);
    if (ec == std::errc::directory_not_empty) {
        return SimulationServerSocket::SweepResult::Live;
    }
    return ec ? unremovable(directory, ec) : SimulationServerSocket::SweepResult::Removed;
}

}  // namespace

// The asio transport, kept out of the header (see SimulationServerSocket::Impl forward declaration).
struct SimulationServerSocket::Impl {
    asio::io_context io;
    stream_protocol::acceptor acceptor{io};
    std::thread io_thread;

    // Per-connection serving state, held only while a handler is set. Finished connections (peer
    // disconnected, flagged by the serving thread) are reaped so this doesn't grow unbounded across
    // connect/disconnect cycles. Guarded: registered/reaped on the io_thread, torn down on the
    // destructor thread.
    struct Connection {
        std::shared_ptr<stream_protocol::socket> socket;
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> finished;
    };

    std::mutex connections_mutex;
    std::vector<Connection> connections;
    bool stopping = false;
};

SimulationServerSocket::SimulationServerSocket(const std::filesystem::path& socket_path) :
    socket_path_(socket_path), impl_(std::make_unique<Impl>()) {}

std::unique_ptr<SimulationServerSocket> SimulationServerSocket::try_create(const std::filesystem::path& socket_path) {
    std::unique_ptr<SimulationServerSocket> socket(new SimulationServerSocket(socket_path));
    if (!socket->bind_and_listen()) {
        return nullptr;
    }
    // Bound and connectable now (presence/liveness); serving begins when serve() is called with a
    // handler bound to the owner's backend.
    return socket;
}

std::unique_ptr<SimulationServerSocket> SimulationServerSocket::create(const std::filesystem::path& socket_path) {
    auto socket = try_create(socket_path);
    if (!socket) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format(
                "Cannot host a simulation server at {}: a live server holds it, or it belongs to another user.",
                socket_path.string()));
    }
    return socket;
}

void SimulationServerSocket::serve(RequestHandler request_handler) {
    UMD_ASSERT(bound_, error::RuntimeError, "serve() called on a simulation server socket that is not bound.");
    UMD_ASSERT(
        static_cast<bool>(request_handler), error::RuntimeError, "serve() requires a non-empty request handler.");
    UMD_ASSERT(
        !impl_->io_thread.joinable(),
        error::RuntimeError,
        "serve() called on a simulation server socket already serving.");

    // Install the handler before the accept loop starts, so it is set before any connection
    // thread reads it -- no mutation of request_handler_ once the io_thread is running.
    request_handler_ = std::move(request_handler);
    do_accept();
    impl_->io_thread = std::thread([this] { impl_->io.run(); });
}

void SimulationServerSocket::do_accept() {
    auto sock = std::make_shared<stream_protocol::socket>(impl_->io);
    impl_->acceptor.async_accept(*sock, [this, sock](const std::error_code& ec) {
        // A non-aborted error or io_context::stop() (teardown) ends the loop.
        if (ec) {
            return;
        }

        // Serve the connection on its own thread until the peer disconnects. do_accept only runs
        // while serving, so request_handler_ is always set here.
        // asio leaves accepted sockets non-blocking (for async I/O); the serving thread does
        // synchronous, blocking transport reads/writes on it, so clear that flag first. If that
        // fails, the blocking reads/writes would error immediately -- drop this connection cleanly
        // and keep accepting rather than spawn a thread that can't serve.
        std::error_code block_ec;
        sock->native_non_blocking(false, block_ec);
        if (block_ec) {
            do_accept();
            return;
        }

        {
            std::lock_guard<std::mutex> lock(impl_->connections_mutex);
            // A connection accepted during teardown is simply dropped (sock released here).
            if (!impl_->stopping) {
                // Reap connections whose serving thread has already exited (peer disconnected), so
                // the bookkeeping doesn't grow without bound across connect/disconnect cycles.
                for (auto it = impl_->connections.begin(); it != impl_->connections.end();) {
                    if (it->finished->load()) {
                        if (it->thread.joinable()) {
                            it->thread.join();
                        }
                        it = impl_->connections.erase(it);
                    } else {
                        ++it;
                    }
                }

                // Capture the handler by copy so the thread never touches `this`; keep `sock`
                // alive so the socket stays open for the whole session; set `finished` on exit so
                // this connection can be reaped above.
                auto finished = std::make_shared<std::atomic<bool>>(false);
                std::thread thread([handler = request_handler_, sock, finished] {
                    try {
                        while (true) {
                            send_framed(*sock, handler(recv_framed(*sock)));
                        }
                    } catch (const std::exception&) {
                        // Peer disconnected (recv_framed threw on EOF), a socket error, or the
                        // handler threw: the session ends. Teardown joins this thread; the socket
                        // closes with `sock`.
                    }
                    // `sock` stays open until this connection is reaped, so signal EOF now: a
                    // client waiting on a reply this session will never send must not hang.
                    // shutdown() rather than close(), so teardown never touches a reused fd.
                    std::error_code ec;
                    sock->shutdown(stream_protocol::socket::shutdown_both, ec);
                    finished->store(true);
                });
                impl_->connections.push_back({sock, std::move(thread), finished});
            }
        }

        do_accept();
    });
}

bool SimulationServerSocket::is_live(const std::filesystem::path& socket_path) {
    // is_live() is a predicate; a path too long to fit sockaddr_un can't name a reachable
    // listener, so report not-live rather than throwing.
    const std::string path = socket_path.string();
    if (path.size() >= sizeof(sockaddr_un::sun_path)) {
        return false;
    }
    // A raw socket rather than asio: asio's connect() either blocks on a full accept queue or, on a
    // non-blocking socket, reports that EAGAIN as a successful connect, so only a raw connect tells
    // a busy listener apart.
    const int probe = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (probe < 0) {
        return false;
    }
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    path.copy(address.sun_path, path.size());
    const bool connected = ::connect(probe, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
    const int connect_errno = errno;
    ::close(probe);
    // EAGAIN means a listener holds the path but its accept queue is full: busy, not stale.
    // EACCES (no write permission on the socket, e.g. another user's) comes back before the kernel
    // looks for a listener, so a live socket and a stale one look alike; either way it is never this
    // user's to reclaim, so report it as live.
    return connected || connect_errno == EAGAIN || connect_errno == EACCES;
}

bool SimulationServerSocket::bind_and_listen() {
    // Every directory created on the way to the socket is owner-only, so other users can neither
    // look up the socket nor rename or remove a directory on its path to swap in their own.
    // Directories that already exist (e.g. the system temp dir) are left untouched: there the
    // socket's own mode, set below, is what keeps it private.
    std::vector<std::filesystem::path> missing_dirs;
    std::error_code exists_ec;
    for (std::filesystem::path dir = socket_path_.parent_path();
         !dir.empty() && !std::filesystem::exists(dir, exists_ec);
         dir = dir.parent_path()) {
        missing_dirs.push_back(dir);
    }
    // Top-down, so each directory is owner-only before anything is created inside it.
    for (auto dir = missing_dirs.rbegin(); dir != missing_dirs.rend(); ++dir) {
        create_owner_only_directory(*dir);
    }

    // Claimed before binding, so a sweep cannot judge the directory abandoned and remove it from
    // under the socket about to be bound in it.
    if (const auto server_directory = resolve_server_directory(socket_path_.parent_path())) {
        const Hold claim = hold_claim(*server_directory);
        // Given back by the destructor if this call fails from here on.
        taken_claim_fd_ = claim.fd;
        if (claim.status == Hold::Status::HeldElsewhere) {
            UMD_THROW(
                error::RuntimeError,
                fmt::format(
                    "Cannot host a simulation server in {}: another live process has claimed it. Host from the "
                    "process that allocated it (or a child it forked), or let that process exit first.",
                    server_directory->string()));
        }
        if (claim.status == Hold::Status::Missing) {
            UMD_THROW(
                error::RuntimeError,
                fmt::format(
                    "Cannot host a simulation server in {}: it was removed while being claimed (a sweep cleared "
                    "what its previous owner left); try again.",
                    server_directory->string()));
        }
    }

    const stream_protocol::endpoint endpoint = make_endpoint(socket_path_);

    // The acceptor closes its fd on destruction (RAII), so error paths only need to undo the
    // socket *file* that bind() created -- the fd is handled when this object is torn down.
    std::error_code ec;
    impl_->acceptor.open(endpoint.protocol(), ec);
    if (ec) {
        UMD_THROW(error::RuntimeError, fmt::format("Failed to create simulation server socket: {}", ec.message()));
    }

    impl_->acceptor.bind(endpoint, ec);
    // Compare against asio's own error constant: standalone asio uses a system category that
    // does not bridge to std::generic_category, so `ec == std::errc::address_in_use` is false.
    if (ec == asio::error::address_in_use) {
        // Something already holds the path. A live owner means we must attach as a client
        // instead (return false); a stale leftover (crashed owner) is reclaimed.
        //
        // Reclaim is best-effort and assumes a single contender per path: the
        // is_live() -> remove() -> re-bind() sequence is a TOCTOU window, so two
        // processes racing to reclaim the same stale socket (or a new owner binding in
        // the gap) is undefined. The socket dir is assumed trusted (see
        // default_socket_path), which is what makes this acceptable. A socket this user may
        // not connect to (another user's) reads as live, so it is never reclaimed.
        if (is_live(socket_path_)) {
            return false;
        }
        // Reclaim only an actual stale socket. A non-socket object squatting the path (regular
        // file, dir) also yields EADDRINUSE on bind; refuse to unlink it rather than destroy
        // unrelated data, even though the dir is assumed trusted. remove() errors are surfaced
        // (not ignored) so a failed reclaim doesn't fall through to a confusing re-bind failure.
        std::error_code stat_ec;
        if (!std::filesystem::is_socket(socket_path_, stat_ec)) {
            UMD_THROW(
                error::RuntimeError,
                fmt::format(
                    "Cannot host simulation server: {} is in use by a non-socket file; refusing to remove it",
                    socket_path_.string()));
        }
        std::error_code remove_ec;
        std::filesystem::remove(socket_path_, remove_ec);
        if (remove_ec) {
            UMD_THROW(
                error::RuntimeError,
                fmt::format(
                    "Failed to reclaim stale simulation server socket at {}: {}",
                    socket_path_.string(),
                    remove_ec.message()));
        }
        impl_->acceptor.bind(endpoint, ec);
        if (ec) {
            UMD_THROW(
                error::RuntimeError,
                fmt::format(
                    "Failed to bind simulation server socket at {} after reclaim: {}",
                    socket_path_.string(),
                    ec.message()));
        }
    } else if (ec) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format("Failed to bind simulation server socket at {}: {}", socket_path_.string(), ec.message()));
    }

    // connect() to a UNIX socket requires write permission on the file, so an owner-only mode
    // keeps every other user from attaching; bind() left it umask-dependent. Set before listen(),
    // so the socket never accepts a connection under a wider mode.
    std::error_code perm_ec;
    std::filesystem::permissions(
        socket_path_,
        std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
        std::filesystem::perm_options::replace,
        perm_ec);
    if (perm_ec) {
        std::filesystem::remove(socket_path_);
        UMD_THROW(
            error::RuntimeError,
            fmt::format(
                "Failed to set permissions on simulation server socket at {}: {}",
                socket_path_.string(),
                perm_ec.message()));
    }

    impl_->acceptor.listen(/*backlog=*/16, ec);
    if (ec) {
        std::filesystem::remove(socket_path_);
        UMD_THROW(
            error::RuntimeError,
            fmt::format("Failed to listen on simulation server socket at {}: {}", socket_path_.string(), ec.message()));
    }

    // Bound and connectable (liveness) now; the accept loop and io_thread start in serve().
    bound_ = true;
    return true;
}

SimulationServerSocket::~SimulationServerSocket() {
    // Only a successfully-bound owner tears down and removes the file. A never-bound object
    // (try_create() lost to a live owner and returned nullptr) must not delete the live
    // owner's socket. The throwing ctor is safe either way: if bind_and_listen() throws,
    // bound_ is still false, so this destructor is a no-op for the file. It gives back only a
    // claim that attempt took.
    if (!bound_) {
        if (taken_claim_fd_ >= 0) {
            give_back_claim(taken_claim_fd_);
        }
        return;
    }

    // Stop serving: mark stopping (so a racing accept won't start a new session) and shut down
    // every live connection so its serving thread, blocked in recv_framed, sees EOF and exits.
    {
        std::lock_guard<std::mutex> lock(impl_->connections_mutex);
        impl_->stopping = true;
        for (const auto& connection : impl_->connections) {
            std::error_code ec;
            connection.socket->shutdown(stream_protocol::socket::shutdown_both, ec);
        }
    }
    for (auto& connection : impl_->connections) {
        if (connection.thread.joinable()) {
            connection.thread.join();
        }
    }

    // Wake the accept loop and let impl_->io.run() return; the acceptor fd is closed by the
    // acceptor's destructor (RAII) when impl_ is destroyed.
    impl_->io.stop();
    if (impl_->io_thread.joinable()) {
        impl_->io_thread.join();
    }
    // Non-throwing overload: the destructor is implicitly noexcept, so a thrown
    // filesystem_error would call std::terminate. Cleanup is best-effort.
    std::error_code ec;
    std::filesystem::remove(socket_path_, ec);
    if (const auto server_directory = resolve_server_directory(socket_path_.parent_path())) {
        release_claim(*server_directory);
    }
}

std::filesystem::path SimulationServerSocket::allocate_server_directory() {
    const std::filesystem::path base = std::filesystem::temp_directory_path();
    for (int index = 0; index < kMaxServerIndex; ++index) {
        const std::filesystem::path dir = base / fmt::format("{}{}", kServerDirPrefix, index);
        // mkdir is atomic, so the winner of a race claims the index and everyone else moves on.
        // EEXIST means taken (by this or another user) -- move to the next index; any other error
        // (e.g. permissions, read-only fs) is surfaced immediately rather than spinning
        // kMaxServerIndex times and hiding it behind a generic message.
        if (!create_owner_only_directory(dir)) {
            continue;
        }
        // The claim is lost only to a sweep that judged the directory abandoned in the instant
        // before it was locked; that index is going away, so move on.
        if (hold_claim(dir).status == Hold::Status::TakenNow) {
            return dir;
        }
    }
    UMD_THROW(
        error::RuntimeError, fmt::format("Could not allocate a simulation server directory under {}", base.string()));
}

SimulationServerSocket::SweepResult SimulationServerSocket::sweep_server_directory(
    const std::filesystem::path& directory) {
    ClaimAttempt claim = try_take_claim(directory, /*create=*/false);
    bool created_claim_file = false;
    if (claim.status == ClaimAttempt::Status::Missing) {
        // No claim file: a directory between allocation's mkdir and its claim, which has no socket
        // yet and is kept, or one made by a UMD that predates claims, judged under a claim taken
        // here so no host can claim it in between.
        if (sockets_in_directory(directory).empty()) {
            return SweepResult::Live;
        }
        claim = try_take_claim(directory, /*create=*/true);
        created_claim_file = claim.status == ClaimAttempt::Status::Taken;
    }
    switch (claim.status) {
        case ClaimAttempt::Status::HeldElsewhere:
        case ClaimAttempt::Status::Missing:  // the directory was removed meanwhile
            return SweepResult::Live;
        case ClaimAttempt::Status::Failed:
            // Without the claim nothing stops a host from taking the directory over, so it is kept.
            log_debug(LogUMD, "Could not claim {} to sweep it: {}", directory.string(), std::strerror(claim.error));
            return SweepResult::Live;
        case ClaimAttempt::Status::Taken: {
            // A listener next to a free claim belongs to a host that takes no claim (an older UMD).
            // Judged and removed while holding the claim, so no host that takes the claim can take
            // the directory over in between. A host that takes none is judged by its sockets alone,
            // as its own UMD's sweep judges it: one binding a socket meanwhile can still lose it.
            const SweepResult result = has_live_socket(sockets_in_directory(directory))
                                           ? SweepResult::Live
                                           : remove_claimed_server_directory(directory);
            // A claim file this sweep added to a directory it keeps goes again: the older UMD that
            // owns the directory removes it only once empty, and knows nothing of the claim file.
            // Only while it is still this sweep's file -- a fresh one is a new host's.
            const std::filesystem::path claim_path = directory / kClaimFileName;
            if (created_claim_file && refers_to(claim.fd, claim_path)) {
                std::error_code ec;
                std::filesystem::remove(claim_path, ec);
            }
            ::close(claim.fd);
            return result;
        }
    }
    return SweepResult::Live;
}

std::map<int, std::filesystem::path> SimulationServerSocket::list_server_directories() {
    std::map<int, std::filesystem::path> servers;
    std::error_code ec;
    std::filesystem::directory_iterator it(std::filesystem::temp_directory_path(), ec);
    if (ec) {
        return servers;
    }
    const uid_t uid = ::geteuid();
    for (const auto& entry : it) {
        // Only a real directory this user owns is one of its servers. lstat, not stat: the temp dir
        // is world-writable, so a symlink named tt-umd-sim-server-<index> could otherwise make an
        // arbitrary target enumerate as a server.
        struct stat st {};

        if (::lstat(entry.path().c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != uid) {
            continue;
        }
        if (const std::optional<int> index = server_index_from_directory_path(entry.path())) {
            servers.emplace(*index, entry.path());
        }
    }
    return servers;
}

std::optional<int> SimulationServerSocket::server_index_from_directory_path(const std::filesystem::path& directory) {
    // Inverse of allocate_server_directory()'s "tt-umd-sim-server-<index>". Kept next to it so the
    // naming convention lives in exactly one place.
    const std::string name = directory.filename().string();
    if (name.size() <= kServerDirPrefix.size() || name.compare(0, kServerDirPrefix.size(), kServerDirPrefix) != 0) {
        return std::nullopt;
    }
    const std::string digits = name.substr(kServerDirPrefix.size());
    // Require a plain run of digits so e.g. "tt-umd-sim-server-x" doesn't parse.
    if (digits.empty() || digits.find_first_not_of("0123456789") != std::string::npos) {
        return std::nullopt;
    }
    try {
        return std::stoi(digits);
    } catch (const std::exception&) {
        return std::nullopt;  // out of int range
    }
}

std::filesystem::path SimulationServerSocket::default_socket_path(
    const std::filesystem::path& server_directory, ChipId chip_id) {
    // One socket per chip inside the server's directory: the name carries no uid, so every process
    // of the owning user resolves the same path and attaches to the host. The path is predictable,
    // so the directory is assumed trusted; an allocated server directory and the socket are both
    // owner-only (see allocate_server_directory, bind_and_listen), so no other user can connect to
    // or squat it there.
    return server_directory / fmt::format("tt-umd-sim-{}.sock", chip_id);
}

std::optional<ChipId> SimulationServerSocket::chip_id_from_socket_path(const std::filesystem::path& socket_path) {
    // Inverse of default_socket_path()'s "tt-umd-sim-<chip_id>.sock". Kept next to it so the naming
    // convention lives in exactly one place.
    constexpr std::string_view prefix = "tt-umd-sim-";
    constexpr std::string_view suffix = ".sock";
    const std::string filename = socket_path.filename().string();
    const std::string_view name = filename;
    if (name.size() <= prefix.size() + suffix.size() || name.substr(0, prefix.size()) != prefix ||
        name.substr(name.size() - suffix.size()) != suffix) {
        return std::nullopt;
    }
    const std::string_view digits = name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
    // Reject a leading zero (except the lone "0") so "tt-umd-sim-0.sock" and "tt-umd-sim-00.sock"
    // can't both parse to chip 0 and silently collide in a directory listing.
    if (digits.size() > 1 && digits.front() == '0') {
        return std::nullopt;
    }
    // from_chars doesn't throw and rejects signs/whitespace/junk; require it to consume every digit.
    int chip_id = 0;
    const auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), chip_id);
    if (ec != std::errc{} || ptr != digits.data() + digits.size()) {
        return std::nullopt;
    }
    return static_cast<ChipId>(chip_id);
}

void SimulationServerSocket::assert_directory_readable(const std::filesystem::path& directory) {
    std::error_code ec;
    std::filesystem::directory_iterator listing(directory, ec);
    UMD_ASSERT(
        !ec,
        error::RuntimeError,
        fmt::format(
            "Cannot read simulator directory {}: {}. A simulation server directory is private to the user who "
            "started the server.",
            directory.string(),
            ec.message()));
}

std::map<ChipId, std::filesystem::path> SimulationServerSocket::sockets_in_directory(
    const std::filesystem::path& directory) {
    std::map<ChipId, std::filesystem::path> sockets;
    // directory_iterator(dir, ec) sets ec if the path is not a directory or cannot be read; in
    // either case there are no per-chip sockets to report, so return empty and let a caller
    // enumerating many directories carry on past one it cannot read.
    std::error_code ec;
    std::filesystem::directory_iterator it(directory, ec);
    if (ec) {
        return sockets;
    }
    for (const auto& entry : it) {
        std::error_code sock_ec;
        if (!entry.is_socket(sock_ec)) {
            continue;
        }
        if (const std::optional<ChipId> chip_id = chip_id_from_socket_path(entry.path())) {
            sockets.emplace(*chip_id, entry.path());
        }
    }
    return sockets;
}

}  // namespace tt::umd
