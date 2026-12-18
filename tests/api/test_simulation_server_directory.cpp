// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// Server-directory management through SimulationConnector: it works in every build, with or without simulation
// support, and needs no simulator.

#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <vector>

#include "simulation/simulation_server_socket.hpp"
#include "tests/test_utils/simulation_socket_test_utils.hpp"
#include "tests/test_utils/simulator_layout.hpp"
#include "tt-umd/simulation/simulation_connector.hpp"

using namespace tt::umd;
using tt::umd::test_utils::count_directory;

// A directory nothing serves from is a simulator build to host, not a server to attach to.
TEST(SimulationServerDirectory, DirectoryWithoutSocketsIsAHost) {
    const test_utils::SimulatorLayout simulator;

    EXPECT_EQ(SimulationConnector::role_for(simulator.directory()), SimulationConnector::Role::Host);
}

// A socket file proves only that someone bound the path once. A directory holding nothing but
// sockets a crashed host left behind is not a server to attach to, nor an RTL build to host.
TEST(SimulationServerDirectory, RoleForThrowsOnADirectoryOfOnlyStaleSockets) {
    const test_utils::ScopedServerDirectory directory(SimulationServerSocket::allocate_server_directory());
    test_utils::leave_stale_socket(SimulationServerSocket::default_socket_path(directory.path(), 0));

    EXPECT_THROW(SimulationConnector::role_for(directory.path()), std::exception);
}

// A socket the caller may not connect to (another user's host) reads as live, so the directory is a
// server to attach to rather than one of only stale sockets.
TEST(SimulationServerDirectory, RoleForIsClientForASocketTheCallerMayNotConnectTo) {
    const test_utils::ScopedServerDirectory directory(SimulationServerSocket::allocate_server_directory());
    // Listable by everyone, so only the socket itself keeps the caller out.
    std::filesystem::permissions(directory.path(), static_cast<std::filesystem::perms>(0755));
    auto host = SimulationServerSocket::create(SimulationServerSocket::default_socket_path(directory.path(), 0));

    EXPECT_TRUE(test_utils::holds_for_a_user_who_may_not_connect(host->socket_path(), [&directory] {
        return SimulationConnector::role_for(directory.path()) == SimulationConnector::Role::Client;
    }));
}

// A directory the caller cannot list (another user's server directory) is neither a server it can
// attach to nor an RTL build to host.
TEST(SimulationServerDirectory, RoleForThrowsOnADirectoryTheCallerCannotRead) {
    const test_utils::ScopedServerDirectory directory(SimulationServerSocket::allocate_server_directory());

    EXPECT_TRUE(test_utils::holds_for_a_user_who_may_not_read(directory.path(), [&directory] {
        return test_utils::throws([&directory] { return SimulationConnector::role_for(directory.path()); });
    }));
}

// A killed host leaves its sockets behind, and stat() cannot tell one of those from a live host's.
// Nothing can attach to that directory, so it is not a server: listing must both leave it out and
// clear it up, without anyone having to ask for a sweep.
TEST(SimulationServerDirectory, ListingLeavesOutAndClearsUpAServerWhoseHostIsGone) {
    test_utils::ServerDirectoryOfAnotherProcess directory;
    test_utils::leave_stale_socket(SimulationServerSocket::default_socket_path(directory.path(), 0));
    directory.kill_owner();

    EXPECT_EQ(count_directory(SimulationConnector::list_servers(), directory.path()), 0);
    EXPECT_FALSE(std::filesystem::exists(directory.path()));
}

// The same sweep, reported rather than silent: a caller that wants to clear up without listing --
// and to say what it cleared up -- gets the servers that were removed.
TEST(SimulationServerDirectory, PruneReportsTheServerItCleared) {
    test_utils::ServerDirectoryOfAnotherProcess directory;
    test_utils::leave_stale_socket(SimulationServerSocket::default_socket_path(directory.path(), 0));
    directory.kill_owner();

    EXPECT_EQ(count_directory(SimulationConnector::prune_dead_servers(), directory.path()), 1);
    EXPECT_FALSE(std::filesystem::exists(directory.path()));
    // Gone means gone: a second sweep has nothing left to report.
    EXPECT_EQ(count_directory(SimulationConnector::prune_dead_servers(), directory.path()), 0);
}

// A host that died after claiming its directory but before binding a socket left nothing to probe,
// yet its claim says it is gone.
TEST(SimulationServerDirectory, PruneClearsUpAServerWhoseHostDiedBeforeServing) {
    test_utils::ServerDirectoryOfAnotherProcess directory;
    directory.kill_owner();

    EXPECT_EQ(count_directory(SimulationConnector::prune_dead_servers(), directory.path()), 1);
    EXPECT_FALSE(std::filesystem::exists(directory.path()));
}

// A directory made by a UMD that predates claims has none to test, so its sockets decide: one whose
// every socket is stale is gone.
TEST(SimulationServerDirectory, PruneClearsUpAnUnclaimedServerWhoseSocketsAreStale) {
    test_utils::ServerDirectoryOfAnotherProcess directory;
    std::filesystem::remove(directory.path() / "server.lock");
    test_utils::leave_stale_socket(SimulationServerSocket::default_socket_path(directory.path(), 0));
    directory.kill_owner();

    EXPECT_EQ(count_directory(SimulationConnector::prune_dead_servers(), directory.path()), 1);
    EXPECT_FALSE(std::filesystem::exists(directory.path()));
}

// Both halves come from one pass, so a caller acting on the live list and on what was swept sees
// one consistent view rather than two scans that can disagree.
TEST(SimulationServerDirectory, ScanReportsBothHalvesFromOnePass) {
    test_utils::ServerDirectoryOfAnotherProcess gone;
    gone.kill_owner();
    const std::filesystem::path coming_up = SimulationServerSocket::allocate_server_directory();

    const SimulationConnector::ServerScan scan = SimulationConnector::scan_servers();

    EXPECT_EQ(count_directory(scan.removed, gone.path()), 1);
    EXPECT_EQ(count_directory(scan.live, gone.path()), 0);
    // The directory this process claimed is on the other side of the same pass.
    EXPECT_EQ(count_directory(scan.live, coming_up), 1);
    EXPECT_FALSE(std::filesystem::exists(gone.path()));
    EXPECT_TRUE(std::filesystem::is_directory(coming_up));
}

// A host that has claimed its directory and not bound its socket yet is still coming up, so neither
// the listing nor the sweep may act on it.
TEST(SimulationServerDirectory, KeepsAClaimedServerDirectoryWithNoSocketYet) {
    const std::filesystem::path directory = SimulationServerSocket::allocate_server_directory();

    EXPECT_EQ(count_directory(SimulationConnector::list_servers(), directory), 1);
    EXPECT_EQ(count_directory(SimulationConnector::prune_dead_servers(), directory), 0);
    EXPECT_TRUE(std::filesystem::is_directory(directory));
}

// The claim, not the sockets, is what keeps a server: one whose owner lives is kept even when every
// socket in it is stale.
TEST(SimulationServerDirectory, KeepsAServerWhoseOwnerIsAliveDespiteStaleSockets) {
    const test_utils::ServerDirectoryOfAnotherProcess directory;
    test_utils::leave_stale_socket(SimulationServerSocket::default_socket_path(directory.path(), 0));

    EXPECT_EQ(count_directory(SimulationConnector::prune_dead_servers(), directory.path()), 0);
    EXPECT_TRUE(std::filesystem::is_directory(directory.path()));
}

// The sweep covers the calling user's servers only: another user's server is left alone even when
// its host is gone, though root could remove it. Giving a directory another owner needs root, which
// the CI containers run as; no sweep of ours clears it up afterwards, so the test does.
TEST(SimulationServerDirectory, PruneLeavesAnotherUsersServerAlone) {
    if (::geteuid() != 0) {
        GTEST_SKIP() << "needs root to give a directory another owner";
    }
    test_utils::ServerDirectoryOfAnotherProcess owner;
    const test_utils::ScopedServerDirectory directory(owner.path());
    test_utils::leave_stale_socket(SimulationServerSocket::default_socket_path(directory.path(), 0));
    owner.kill_owner();
    const uid_t nobody = 65534;
    ASSERT_EQ(::chown(directory.path().c_str(), nobody, nobody), 0);

    EXPECT_EQ(count_directory(SimulationConnector::prune_dead_servers(), directory.path()), 0);
    EXPECT_TRUE(std::filesystem::is_directory(directory.path()));
}

// Another spelling of a server directory is still that directory: a host that takes over a dead
// owner's directory through it claims it, so the sweep keeps it and the host's shutdown clears it
// up.
TEST(SimulationServerDirectory, HostingThroughAnotherSpellingOfTheDirectoryClaimsIt) {
    test_utils::ServerDirectoryOfAnotherProcess directory;
    directory.kill_owner();

    auto host = SimulationServerSocket::create(SimulationServerSocket::default_socket_path(directory.path() / ".", 0));

    EXPECT_EQ(count_directory(SimulationConnector::list_servers(), directory.path()), 1);
    EXPECT_EQ(count_directory(SimulationConnector::prune_dead_servers(), directory.path()), 0);
    host.reset();
    EXPECT_FALSE(std::filesystem::exists(directory.path()));
}

// A UMD that predates claims serves without taking one, so a free claim beside a listening socket
// still means a live host: listing keeps it and the sweep leaves it alone.
TEST(SimulationServerDirectory, KeepsAServerWhoseHostServesWithoutAClaim) {
    test_utils::ServerDirectoryOfAnotherProcess directory;
    directory.kill_owner();
    ASSERT_TRUE(std::filesystem::exists(directory.path() / "server.lock"));  // left behind, no longer held
    const std::filesystem::path socket = SimulationServerSocket::default_socket_path(directory.path(), 0);
    const test_utils::ListenerWithoutClaim host(socket);

    EXPECT_EQ(count_directory(SimulationConnector::list_servers(), directory.path()), 1);
    EXPECT_EQ(count_directory(SimulationConnector::prune_dead_servers(), directory.path()), 0);
    EXPECT_TRUE(std::filesystem::exists(socket));

    std::filesystem::remove_all(directory.path());
}

// A failed attempt to host beside a host that serves without a claim gives back the claim it took, so
// once the other host is gone its directory is cleared up while this process still runs.
TEST(SimulationServerDirectory, PruneClearsUpAServerThisProcessFailedToHostIn) {
    test_utils::ServerDirectoryOfAnotherProcess directory;
    directory.kill_owner();
    const std::filesystem::path socket = SimulationServerSocket::default_socket_path(directory.path(), 0);
    {
        const test_utils::ListenerWithoutClaim host(socket);
        EXPECT_THROW(SimulationServerSocket::create(socket), std::exception);
    }
    ASSERT_TRUE(std::filesystem::exists(socket));  // left behind by the host that is gone

    EXPECT_EQ(count_directory(SimulationConnector::prune_dead_servers(), directory.path()), 1);
    EXPECT_FALSE(std::filesystem::exists(directory.path()));
}

// A failed attempt to host does not give up a claim the process held before it: a directory it
// allocated stays claimed for its whole life, so the sweep keeps it.
TEST(SimulationServerDirectory, KeepsAServerDirectoryThisProcessAllocatedAfterAFailedHost) {
    const std::filesystem::path directory = SimulationServerSocket::allocate_server_directory();
    const std::filesystem::path socket = SimulationServerSocket::default_socket_path(directory, 0);
    { std::ofstream(socket) << "not a socket"; }
    EXPECT_THROW(SimulationServerSocket::create(socket), std::exception);

    EXPECT_EQ(count_directory(SimulationConnector::prune_dead_servers(), directory), 0);
    EXPECT_TRUE(std::filesystem::is_directory(directory));
}

// A directory made by a UMD that predates claims has no claim file at all, so a socket its host
// still listens on is what keeps it: listing reports it and the sweep leaves it alone.
TEST(SimulationServerDirectory, KeepsAnUnclaimedServerWithALiveHost) {
    test_utils::ServerDirectoryOfAnotherProcess directory;
    std::filesystem::remove(directory.path() / "server.lock");
    directory.kill_owner();
    const std::filesystem::path socket = SimulationServerSocket::default_socket_path(directory.path(), 0);
    const test_utils::ListenerWithoutClaim host(socket);

    EXPECT_EQ(count_directory(SimulationConnector::list_servers(), directory.path()), 1);
    EXPECT_EQ(count_directory(SimulationConnector::prune_dead_servers(), directory.path()), 0);
    EXPECT_TRUE(std::filesystem::exists(socket));

    std::filesystem::remove_all(directory.path());
}

// A server directory an older UMD made may be writable by other users, so anyone can leave a FIFO
// under the claim file's name there; the sweep must not block opening it. Run in a child with a deadline, so a hang
// fails this test rather than stalling the whole run.
TEST(SimulationServerDirectory, AFifoInPlaceOfTheClaimFileDoesNotHangTheSweep) {
    test_utils::ServerDirectoryOfAnotherProcess directory;
    directory.kill_owner();
    const std::filesystem::path claim_file = directory.path() / "server.lock";
    std::filesystem::remove(claim_file);
    ASSERT_EQ(::mkfifo(claim_file.c_str(), 0600), 0);

    EXPECT_EXIT(
        {
            ::alarm(10);
            SimulationConnector::list_servers();
            SimulationConnector::prune_dead_servers();
            std::_Exit(0);
        },
        ::testing::ExitedWithCode(0),
        "");

    std::filesystem::remove_all(directory.path());
}
