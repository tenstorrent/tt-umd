// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <fmt/format.h>
#include <nanobind/nanobind.h>
#include <nanobind/stl/filesystem.h>
#include <nanobind/stl/map.h>
#include <nanobind/stl/optional.h>
#include <nanobind/stl/pair.h>
#include <nanobind/stl/shared_ptr.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/tuple.h>
#include <nanobind/stl/unique_ptr.h>
#include <nanobind/stl/vector.h>

#include "tt-umd-workload/cluster.hpp"
#include "tt-umd/cluster_descriptor.hpp"
#include "tt-umd/simulation/simulation_connector.hpp"
#include "tt-umd/simulation/simulator_info.hpp"
#include "tt-umd/tt_device/tt_device.hpp"

namespace nb = nanobind;
// Releases Python's Global Interpreter Lock (GIL) for the duration of the C++ call,
// allowing other Python threads to run in parallel while this binding executes. Pass
// release_gil() as a call guard to nb::class_::def() on methods that don't touch the
// Python interpreter (e.g. blocking device I/O), so callers can drive UMD concurrently
// from multiple Python threads.
using release_gil = nb::call_guard<nb::gil_scoped_release>;

using namespace tt::umd;

#ifdef TT_UMD_BUILD_SIMULATION

namespace {

void bind_simulation_connector(nb::module_ &m) {
    nb::class_<SimulationConnectorOptions>(m, "SimulationConnectorOptions")
        .def(nb::init<>())
        .def_rw(
            "simulator_directory",
            &SimulationConnectorOptions::simulator_directory,
            "The simulator build to host (a TTSim .so or an RTL simulator directory), or the directory a running "
            "server keeps its sockets in to attach as a client.")
        .def_rw(
            "serve_over_sockets",
            &SimulationConnectorOptions::serve_over_sockets,
            "Host path only: publish each simulated chip over a per-chip socket so other processes can attach as "
            "clients. Off by default, so discover() yields private in-process devices.")
        .def_rw(
            "server_directory",
            &SimulationConnectorOptions::server_directory,
            "Host path only: the directory to serve the per-chip sockets in. Empty means allocate a fresh one. "
            "Hosting fails if another live process has claimed it.")
        .def_rw(
            "cluster_descriptor",
            &SimulationConnectorOptions::cluster_descriptor,
            "Not used: a host reports and serves the simulator's own topology (and warns when this is set); a "
            "client takes the topology from the host.")
        .def_rw("num_host_mem_channels", &SimulationConnectorOptions::num_host_mem_channels);

    nb::class_<SimulationServerInfo>(m, "SimulationServerInfo")
        .def_ro("index", &SimulationServerInfo::index, "The server's index, as used by the sim_server tool.")
        .def_ro("directory", &SimulationServerInfo::directory, "The directory this server serves its sockets in.")
        .def_ro(
            "sockets", &SimulationServerInfo::sockets, "Per-chip sockets present in the directory: chip id -> path.")
        .def("__repr__", [](const SimulationServerInfo &self) {
            return fmt::format(
                "SimulationServerInfo(index={}, directory='{}', chips={})",
                self.index,
                self.directory.string(),
                self.sockets.size());
        });

    nb::class_<SimulationConnector> simulation_connector(
        m,
        "SimulationConnector",
        "Entry point for opening simulated devices, mirroring silicon TopologyDiscovery. The role is decided purely "
        "from what simulator_directory points at.");

    nb::enum_<SimulationConnector::Role>(simulation_connector, "Role")
        .value("HOST", SimulationConnector::Role::Host, "This process runs the simulation.")
        .value("CLIENT", SimulationConnector::Role::Client, "This process attaches to a simulation another host runs.");

    nb::class_<SimulationConnector::Connection>(
        simulation_connector,
        "Connection",
        "What a discover() call opened: the role this process took and the simulator behind it.")
        .def_ro(
            "role",
            &SimulationConnector::Connection::role,
            "Whether this process hosts the simulation or attached to one.")
        .def_ro(
            "simulator",
            &SimulationConnector::Connection::simulator,
            "The simulator behind the devices: a libttsim .so path or an RTL build directory. Empty when attached to "
            "a host that predates reporting it.")
        .def_ro("backend", &SimulationConnector::Connection::backend, "Which kind of simulator that is.")
        .def_ro("arch", &SimulationConnector::Connection::arch, "The architecture it simulates.")
        .def_ro(
            "server_directory",
            &SimulationConnector::Connection::server_directory,
            "As a host, the directory it serves its sockets in -- empty when serving is off. As a client, the "
            "directory it attached to.")
        .def_ro(
            "sockets",
            &SimulationConnector::Connection::sockets,
            "The per-chip sockets in that directory: chip id -> path.")
        .def("__repr__", [](const SimulationConnector::Connection &self) {
            return fmt::format(
                "SimulationConnection(role={}, simulator='{}', arch={}, server_directory='{}')",
                self.role == SimulationConnector::Role::Host ? "HOST" : "CLIENT",
                self.simulator.string(),
                tt::arch_to_str(self.arch),
                self.server_directory.string());
        });

    simulation_connector
        .def_static(
            "role_for",
            &SimulationConnector::role_for,
            nb::arg("simulator_directory"),
            release_gil(),
            "Host or client, decided from the path: a directory holding live simulation sockets means a host already "
            "serves there, so attach to it; anything else is a simulator build to host. Raises when the path is a "
            "directory the caller cannot read (e.g. another user's server directory).")
        .def_static(
            "discover",
            [](const SimulationConnectorOptions &options) {
                SimulationConnector::Result result = SimulationConnector::discover(options);
                return std::make_tuple(
                    std::move(result.connection), std::move(result.devices), std::move(result.cluster_descriptor));
            },
            nb::arg("options"),
            release_gil(),
            "Opens the simulated devices for these options. Returns (connection, {chip_id: TTDevice}, "
            "cluster_descriptor) -- the connection says which role this process took and what simulator is behind "
            "it, and the cluster descriptor is the topology those devices sit in. Raises, like role_for, when the "
            "simulator directory cannot be read.")
        .def_static(
            "allocate_server_directory",
            &SimulationConnector::allocate_server_directory,
            release_gil(),
            "Claims a fresh directory for one simulation server (the lowest free index) and returns it, so a caller "
            "can report the location before it starts serving there. The claim is atomic, and held until this process "
            "exits: only this process (or a child it forks) can host there, so to host from another process, let this "
            "one exit first. The directory is private to the calling user.")
        .def_static(
            "scan_servers",
            []() {
                SimulationConnector::ServerScan scan = SimulationConnector::scan_servers();
                return std::make_pair(std::move(scan.live), std::move(scan.removed));
            },
            release_gil(),
            "One pass over the calling user's server directories. Returns (live, removed) -- the servers still open, "
            "and the ones whose host was gone, which this removed. Both come from one scan, so a caller acting on "
            "both sees one consistent view.")
        .def_static(
            "list_servers",
            &SimulationConnector::list_servers,
            release_gil(),
            "The calling user's simulation servers currently open on this machine, ordered by index. A server whose "
            "claiming process has exited is left out, and what it left on disk is cleared up.")
        .def_static(
            "prune_dead_servers",
            &SimulationConnector::prune_dead_servers,
            release_gil(),
            "The same sweep list_servers() does, reporting the other half: the servers whose host was gone, now "
            "removed. A directory is swept only once the process that claimed it has exited.");
}

}  // namespace

#else

namespace {

// Simulation support is not built; the module exposes no SimulationConnector.
void bind_simulation_connector(nb::module_ &) {}

}  // namespace

#endif

void bind_simulation(nb::module_ &m) {
    nb::enum_<SimulationBackendType>(m, "SimulationBackendType")
        .value("TTSIM", SimulationBackendType::TTSIM, "The functional simulator (a libttsim .so).")
        .value("RTL", SimulationBackendType::RTL, "An RTL simulator build.");

    m.def(
        "get_simulator_arch",
        &get_simulator_arch,
        nb::arg("simulator_path"),
        release_gil(),
        "The architecture the simulator at simulator_path (a TTSim .so or an RTL simulator directory) models: the one "
        "its soc_descriptor.yaml declares, else the one its libttsim image reports. The first call for an image "
        "without a soc_descriptor.yaml has to come before any simulator runs in this process. Raises "
        "error.UmdBaseException if UMD was built without simulation support or the architecture cannot be told.");

    m.def(
        "find_simulator_soc_descriptor_path",
        &find_simulator_soc_descriptor_path,
        nb::arg("simulator_path"),
        "The soc_descriptor.yaml the simulator at simulator_path ships (beside a TTSim .so, or inside an RTL simulator "
        "directory), or an empty string when it ships none.");

    m.def(
        "get_simulation_backend",
        &get_simulation_backend,
        nb::arg("device"),
        "Which simulator backs device, whether it runs in this process or in a simulation server device is attached "
        "to; a remote device is backed by whatever backs the device it is reached through. None for a device no "
        "simulator backs, such as silicon reached through the KMD, and for every device when UMD was built without "
        "simulation support.");

    bind_simulation_connector(m);
}
