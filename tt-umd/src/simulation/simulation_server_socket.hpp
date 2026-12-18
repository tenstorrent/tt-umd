// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <vector>

#include "tt-umd/types/cluster_descriptor_types.hpp"

namespace tt::umd {

// Manages a per-chip UNIX domain socket that represents a simulated device on disk
// ("the card"). One socket per simulated chip, kept in a per-server directory
// (allocate_server_directory) so distinct hosts on the same machine never collide.
//
// The socket acts as a presence indicator: if a process can bind the path it becomes the host,
// and create() throws if it cannot claim it. Which role a process takes is decided
// from the path by SimulationConnector, not by racing for the bind; is_live() answers whether a
// host has the path bound and listening, which the socket file's presence alone does not (it says
// nothing about whether that host is still alive, only that one bound it once). On destruction
// the host closes the socket and removes the file.
//
// Request handling is split from binding, so the owner can claim the socket first and begin
// serving only once its backend is ready (the handler dispatches into that backend, which does
// not exist at bind time -- see the host device's adopt_socket()):
//   - bind (create): the socket is bound and connectable -- pure presence/liveness --
//     but accepts nothing until serve() is called.
//   - serve(handler): starts the accept loop; each accepted connection is served on its own
//     thread, which reads one length-prefixed request at a time (see simulation_server_transport),
//     passes the opaque request bytes to the handler, and writes back the framed reply, until the
//     peer disconnects. The socket layer stays protocol-agnostic (it moves opaque payloads); the
//     handler owns encoding/decoding and dispatch. Because a client may share the host, the
//     handler must be safe to call from multiple connection threads.
//
// Internal to the simulation subsystem (not part of the public UMD API). The asio transport
// is held behind a pImpl so this header stays free of asio (a private dependency of the
// library) -- see Impl in the .cpp.
//
// Note: distinct from SimulationHost, which is the (nng) RTL transport over which the
// simulator process connects back into UMD.
class SimulationServerSocket {
public:
    // Serves a single connection: opaque request payload in, opaque reply payload out. Called on
    // a per-connection thread; must be thread-safe if more than one client attaches.
    using RequestHandler = std::function<std::vector<uint8_t>(const std::vector<uint8_t>&)>;

    ~SimulationServerSocket();

    SimulationServerSocket(const SimulationServerSocket&) = delete;
    SimulationServerSocket& operator=(const SimulationServerSocket&) = delete;

    // Binds and listens, reclaiming a socket left behind by a crashed owner. Throws when the path
    // reads as live (see is_live()): a live owner holds it, or it is a socket the caller may not
    // connect to, such as another user's, which is never reclaimed. Throws on real socket errors
    // too. The socket is presence-only (bound + connectable) until serve() installs a handler.
    //
    // The socket is private to the user that creates it: the socket file is owner-only (0600),
    // and every directory this call has to create for it (its parent and any missing ancestors)
    // is owner-only (0700). Directories that already exist are left as they are.
    //
    // In a server directory (see allocate_server_directory) this process must hold the directory's
    // claim: one it allocated already does, and one whose owner is gone is taken over. Throws when
    // another live process holds it. A claim this call takes is given back if the call then fails.
    // Tearing down the directory's last socket removes the directory and releases the claim.
    static std::unique_ptr<SimulationServerSocket> create(const std::filesystem::path& socket_path);

    // True if a listener is currently reachable at socket_path -- i.e. a host holds it bound and
    // listening, as opposed to the path being free or holding a socket file a crashed owner left
    // behind, which are indistinguishable on disk. Does not claim the path, and never blocks: a host
    // that is listening but not accepting (its accept queue full) still reads as live. A socket the
    // caller is not permitted to connect to (e.g. another user's) also reads as live: it cannot be
    // probed, and it is never the caller's to reclaim.
    //
    // Note this is liveness of the bind, not of request handling: a host binds before serve()
    // installs its handler (see the split described above), so a host still coming up reads as
    // live and a client attaching to it will wait on the accept that has not started yet.
    static bool is_live(const std::filesystem::path& socket_path);

    // Starts serving accepted connections through request_handler (see the class comment). Call
    // once, after the backend the handler dispatches into is ready. The handler is installed
    // before the accept loop starts, so it is set before any connection thread reads it.
    void serve(RequestHandler request_handler);

    const std::filesystem::path& socket_path() const { return socket_path_; }

    // Claims a fresh directory for one simulation server: <temp_dir>/tt-umd-sim-server-<index>,
    // for the lowest index not already taken by any user. Each server owns its own directory so
    // two hosts never collide -- even when they serve overlapping chip ids, the sockets live in
    // different directories. The claim is atomic (creating the directory fails if the name
    // exists), so racing hosts get distinct indices. The directory is owner-only (0700) whatever
    // the umask, so other users can neither attach to nor list the sockets in it. Throws if no
    // index is free. A client is then pointed at the returned directory.
    //
    // The calling process holds the claim for as long as it lives -- a forked child shares it, an
    // exec'd program does not -- so sweep_server_directory() removes the directory once it has
    // exited, whether or not it ever served there.
    static std::filesystem::path allocate_server_directory();

    enum class SweepResult {
        Live,         // its owner is alive, so it was left alone
        Removed,      // its owner was gone, and it is removed
        Unremovable,  // its owner was gone, but it could not be removed
    };

    // Removes a server directory whose owner is gone: no live process holds its claim and none of
    // its sockets has a listener (a host from a UMD that predates claims takes none). The verdict
    // and the removal are made holding that claim, taken here for a directory that has no claim
    // file yet, so no host that takes the claim can take the directory over in between. A host from
    // a UMD that predates claims is judged by its sockets alone, as its own UMD's sweep judges it, so
    // one binding a socket during a sweep can still lose its directory. A directory with neither a
    // claim file nor a socket is kept, as one still being allocated, and so is one whose claim
    // cannot be taken.
    static SweepResult sweep_server_directory(const std::filesystem::path& directory);

    // The simulation server directories under the system temp dir that belong to this process's
    // effective user: {index -> directory}, keyed and ordered by index. Other users' directories
    // and symlinks are skipped. This is what a caller enumerating its own servers scans;
    // sockets_in_directory() then lists the chips each one serves.
    static std::map<int, std::filesystem::path> list_server_directories();

    // Inverse of allocate_server_directory()'s naming: pulls the index out of a directory *name*
    // (tt-umd-sim-server-<index>). Returns nullopt when the name doesn't match the convention.
    static std::optional<int> server_index_from_directory_path(const std::filesystem::path& directory);

    // Deterministic per-chip socket path inside a server directory (the naming contract a client
    // connects to): <server_directory>/tt-umd-sim-<chip_id>.sock. No uid in the name: each server
    // has a directory of its own, so the chip id alone is unique within it.
    static std::filesystem::path default_socket_path(const std::filesystem::path& server_directory, ChipId chip_id = 0);

    // Inverse of default_socket_path()'s naming: pulls the chip id out of a socket file *name*
    // (tt-umd-sim-<chip_id>.sock). Returns nullopt when the name doesn't match the convention, so a
    // client enumerating a directory can pick out exactly the per-chip simulation sockets.
    static std::optional<ChipId> chip_id_from_socket_path(const std::filesystem::path& socket_path);

    // The per-chip simulation sockets present in a directory: {chip_id -> socket file}, keyed and
    // ordered by chip id. Only AF_UNIX sockets whose names match the default_socket_path()
    // convention are included; everything else in the directory is ignored. Empty if the path is
    // not a directory, cannot be read, or holds no such sockets.
    //
    // Presence only: a socket here may be one a crashed host left behind, so this is not the set of
    // hosts to attach to. SimulationConnector's classifier narrows it with is_live() and rejects a
    // directory whose sockets are all stale. Presence is what sim_server's `list` needs, since it
    // reports every chip a server published.
    static std::map<ChipId, std::filesystem::path> sockets_in_directory(const std::filesystem::path& directory);

    // Throws if directory cannot be listed. Such a directory would otherwise read as one with no
    // sockets, i.e. an RTL build, and fail later on an unrelated missing file; most likely it is
    // another user's server.
    static void assert_directory_readable(const std::filesystem::path& directory);

private:
    // Non-throwing; only initializes members. Binding happens in bind_and_listen(), driven by
    // the try_create()/create() factories.
    explicit SimulationServerSocket(const std::filesystem::path& socket_path);

    // Like create(), but returns nullptr instead of throwing when the path reads as live. An
    // implementation detail of create(): nothing outside needs the null return, since the
    // role a process takes is decided from the path rather than by racing for the bind.
    static std::unique_ptr<SimulationServerSocket> try_create(const std::filesystem::path& socket_path);

    // Binds + listens (claims the path; connectable for liveness), with the owner-only modes
    // create() promises. Does not accept yet -- the accept loop starts in serve(). Returns false
    // if the path reads as live (see create()); throws on real socket errors.
    bool bind_and_listen();

    // Re-arms the async accept; each accepted connection is handed to a serving thread. Only ever
    // runs while serving (serve() started it), so request_handler_ is always set here.
    void do_accept();

    std::filesystem::path socket_path_;
    // Opaque request/reply handler, installed by serve(). Empty until then: with no handler the
    // accept loop never starts (serve() starts it), so the socket is presence-only -- it binds and
    // is connectable for liveness, but accepts nothing.
    RequestHandler request_handler_;
    // True only after a successful bind_and_listen(); gates teardown so a never-bound
    // object never removes a live owner's socket file.
    bool bound_ = false;
    // The server directory's claim file when bind_and_listen() took the claim itself (-1 when it was
    // already held or there is none), so a never-bound object gives back only a claim it took.
    int taken_claim_fd_ = -1;

    // Holds the asio transport (io_context, acceptor, accept-loop thread). Defined in the .cpp
    // so asio stays out of this header; owns the listen fd (RAII) and the shutdown handshake
    // (io_context::stop() instead of a self-pipe).
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace tt::umd
