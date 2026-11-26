# Tools

## Build flow

In general, see the common build instructions in the main [README](../README.md)

Short instructions for building tools:
```
cmake --preset default
cmake --build --preset default --target umd_tools
```

## Topology tool

The topology tool can be used to generate cluster descriptor which describes system topology of tenstorrent devices.
It shows information such as pci connected chips, remote chips, ethernet connections, harvesting, etc.

You can run the following for more information:
```
./build/tools/umd/topology --help
```

Example output:
```
    ...
    ethernet_connections:
    -
       - chip: 5
          chan: 1
       - chip: 2
          chan: 9
    -
       - chip: 5
          chan: 0
       - chip: 2
          chan: 8
    ...
```

## Telemetry tool

The telemetry tool can be used to read telemetry from ARC. You can provide which pci chips should be polled, the frequency of polling and which telemetry to read.
It has a special mode where it can read some important factors for Wormhole device.

If you want to save the values, you can also pass an output file to write to.

You can run the following for more information:
```
./build/tools/umd/telemetry --help
```

Example output:
```
   ...
   Device id 0 - AICLK: 1350 VCore: 844 Power: 60 Temp: 64.12027
   Device id 0 - AICLK: 1350 VCore: 844 Power: 60 Temp: 64.632965
   Device id 0 - AICLK: 1350 VCore: 844 Power: 60 Temp: 64.632965
   ...
```

## Harvesting tool

The harvesting tool can be used to extract harvesting information for each chip.
It shows harvesting masks for Tensix, DRAM, ETH, and PCIE, and prints core coordinates in different coordinate systems.

You can run the following for more information:
```
./build/tools/umd/harvesting --help
```

## System Health tool

The system health tool can be used to report the health of the system by checking ethernet connections between chips.
It identifies board types, chip IDs, unique IDs, and shows the state of ethernet links.

You can run the following for more information:
```
./build/tools/umd/system_health --help
```

## TLB Virus tool

The TLB virus tool is a stress test tool that allocates TLBs of all available sizes until it fails.
It provides a summary of successful allocations versus total available TLBs per size per device.

You can run the following for more information:
```
./build/tools/umd/tlb_virus --help
```

## Warm Reset tool

The warm reset tool can be used to perform a warm reset on Tenstorrent devices.
It has a specific flag for 6U systems and runs topology discovery after the reset.

You can run the following for more information:
```
./build/tools/umd/warm_reset --help
```

## Lock Virus tool

The lock virus tool inspects all UMD shared-memory locks present in `/dev/shm` and
reports their state. For each lock it reports whether it is free or held, and if
held, the PID and TID of the owning thread. It also enumerates all PCIe devices
and cross-checks against the set of locks that should exist for each device,
reporting any that are missing (i.e. UMD has not yet been used with that device
since the last reboot).

You can run the following for more information:
```
./build/tools/umd/lock_virus --help
```

Lock names are printed with their full `/dev/shm` filename (including the `TT_UMD_LOCK.` prefix).

Example output:
```
=== UMD locks found in /dev/shm (8) ===
  [TT_UMD_LOCK.ARC_MSG                                      ]  FREE
  [TT_UMD_LOCK.ARC_MSG_0_PCIe                               ]  LOCKED  PID=12345 TID=12345
  [TT_UMD_LOCK.CHIP_IN_USE_0_PCIe                           ]  LOCKED  PID=12345 TID=12346
  [TT_UMD_LOCK.MEM_BARRIER_0_PCIe                           ]  FREE
  ...

=== PCIe devices found (1) ===
  device 0

=== Expected locks missing from /dev/shm (1) ===
  [MISSING]  TT_UMD_LOCK.NON_MMIO_0_PCIe
```

### Testing mode

The `--hold-lock <name>` flag acquires a single named mutex and holds it indefinitely, allowing
a second invocation of `lock_virus` to observe it as `LOCKED`:

```
# Terminal 1 – hold the lock
./build/tools/umd/lock_virus --hold-lock ARC_MSG

# Terminal 2 – observe it as LOCKED
./build/tools/umd/lock_virus
```

Press `Ctrl-C` in terminal 1 to release the lock.

## Sim Server tool

The sim server tool manages long-running simulation host processes, so one process can host a
simulation while other UMD processes attach to it as clients over its per-chip socket. It is only
built as part of the UMD tree with the simulation backend enabled (`-DTT_UMD_BUILD_SIMULATION=ON`,
e.g. within the `simulation-tools-python` preset), not by a standalone tools build.

Each host gets its own server directory (`<temp>/tt-umd-sim-server-<index>`), so two hosts on the
same machine never collide — even when they serve the same chip id — and a client attaches by
pointing at a specific server's directory. A server is private to the user who started it: its
directory and sockets are owner-only, and the subcommands below see only your own servers. It has
four subcommands:

- `start [-d|--detach] <simulator.so | rtl-dir>` — serves the simulation in a fresh server
  directory and runs until stopped, printing `server directory: <dir>` once the sockets are up.
  Other UMD processes then attach to it as clients (e.g. a `Cluster` pointed at that directory).
- `list` — lists your currently-open simulation servers, showing each server's index, and for each
  of its chips the chip id, arch/backend, socket path, and which simulator its host is running.
- `kill <server>` — asks a server (by its index from `list`) to shut down in-band over its socket
  (a `SHUTDOWN` request), which tears the host down gracefully; attached clients then fail their
  next request with a clear "server stopped" error. Shutdown goes over the socket rather than by
  PID/signal because a server is known by its directory, not by a pid.
- `prune` — the same sweep `list` does, reported: removes the directories, and the logs, of
  servers whose host is gone, and names each one.

`start` runs in the foreground by default, so a failure is visible and the exit code is real, and
`Ctrl-C` or `SIGTERM` stops the host. `--detach` is what you want for anything long-running: the
host leaves your terminal's session and writes to its own log, and the command returns only once
the sockets are actually serving — so a zero exit status means clients may attach. It reports the
host's pid, its server directory, and where its log went.

A host removes its own server directory, and its log if detached, when it shuts down gracefully,
so a host that was killed or crashed leaves them behind. You do not have to clean up after it:
enumerating the servers is also what clears up after the ones that are gone, so `list` neither
reports such a server nor leaves its directory and log lying around. `sim_server prune` runs the
same sweep and names what it removed. A server's process holds a lock on its directory for as long
as it lives, and the sweep removes a directory only once that lock is free, so it never takes a host
that is still coming up and does clear up after one that died before serving.

You can run the following for more information:
```
./build/tools/umd/sim_server --help
```

Example:
```
$ ./build/tools/umd/sim_server start --detach /path/to/simulator.so
sim_server up: pid 12345, serving /tmp/tt-umd-sim-server-0, log /tmp/sim_server-tt-umd-sim-server-0.log

$ ./build/tools/umd/sim_server start --detach /path/to/other_simulator.so
sim_server up: pid 12346, serving /tmp/tt-umd-sim-server-1, log /tmp/sim_server-tt-umd-sim-server-1.log

$ ./build/tools/umd/sim_server list
SERVER   CHIP   ARCH               SOCKET                                           SIMULATOR
0        0      blackhole/ttsim    /tmp/tt-umd-sim-server-0/tt-umd-sim-0.sock       /path/to/simulator.so
1        0      blackhole/ttsim    /tmp/tt-umd-sim-server-1/tt-umd-sim-0.sock       /path/to/other_simulator.so

$ ./build/tools/umd/sim_server kill 0
Requested shutdown of simulation server 0.

$ ./build/tools/umd/sim_server prune   # after a host was killed rather than shut down
pruned server 1 (/tmp/tt-umd-sim-server-1)
```
