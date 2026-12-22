# DRISC data mover program

The bare-metal program that `drisc_tests` and `DriscDmaQueue` run on DRISC `(0,0)`, the RISC-V core in the DRAM tile of bank 0 on Blackhole. UMD loads it at run time from the ELF that `TT_UMD_DRISC_ELF` names (`DriscMover`, `tt-umd/src/tt_device/protocol/pcie_dma/drisc_mover.hpp`); it is not built by CMake.

- **What it does:** it puts NIU0 in stream mode and serves a 64-slot command ring in L1.
  - R is bank 0 → host and W is host → bank 0, with up to 14 transactions in flight, each with its own NOC transaction ID.
  - Speed on a p150 (PCIe Gen5 x16): R 57.5 GB/s and W 55–56 GB/s for large commands.
- **Raw 4 B writes** are how it raises MSIs: one 4 B NOC write of `data` to (PCIe tile, `addr`), the way ARC raises an MSI.
  - *kick*: send one now.
  - *wake ticket T*: send one once command T is done and its done record has landed, or at once if the program has failed.
  - Both are served only after a done record and every 256 loop passes; a check on every pass cost 2–3 % of bandwidth.
- **Layout and protocol:** `layout.h`, mirrored on the host by `drisc_mover.hpp` (namespace `drisc_mover`). Keep the two in sync and bump `DRISC_ABI_VERSION` / `drisc_mover::VERSION` together.

## Build

```
make -C tests/drisc/program TT_METAL=/path/to/tt-metal
export TT_UMD_DRISC_ELF=$PWD/tests/drisc/program/drisc_pipe.elf
```

It builds with tt-metal's SFPI toolchain and takes only Blackhole register headers from the tt-metal checkout (`TT_METAL` defaults to `$TT_METAL_HOME`). The toolchain is found as tt-metal's `jit_build` finds it, in `$TT_METAL/runtime/sfpi` and then `/opt/tenstorrent/sfpi`; override it with `SFPI=...`.

Without `TT_UMD_DRISC_ELF` the DRISC tests skip, and the run still reports PASSED. The `DriscDmaQueue` tests also need a KMD with the io_uring counter wait (`TENSTORRENT_URING_CMD_WAIT_COUNTER`) and `TENSTORRENT_IOCTL_GET_MSI_TARGET`; they skip on drivers without them.

## Versions

| ABI | Change |
|---|---|
| v4 | Raw 4 B writes (kick, wake ticket) |
| v5 | Host addresses keep bits 57:36. v4 dropped them, so it reached host memory only below 64 GiB. The layout is unchanged; the version tells a host that larger addresses work |
| v6 | `drisc_done.wake`: the count a sleeping host waits on. It follows `done`, but after a failure the program raises it to the armed wake ticket and sends the ticket's raw write, so a sleeping `wait()` sees the error at once instead of at its timeout |

## Host addresses

The program reaches host memory with NOC reads and writes to the PCIe tile. The PCIe tile turns the NOC address into a PCIe address in one of two ways, chosen by bit 60:

| Form | Address the program sends | What the PCIe tile does | Used for |
|---|---|---|---|
| IOVA | the buffer's IOVA, bit 60 clear | passes bits 57:0 upstream untranslated; the IOMMU then translates the IOVA to RAM | `DmaRead`, MSIs, any pinned buffer |
| NOC window | `(1 << 60) + offset` | translates through one of the driver's outbound iATU windows; each maps one buffer pinned or allocated with the NOC flag | `SystemMemoryBuffer::get_noc_address()`; most of the tests |

- **Why both reach every IOVA:** the NIU's `MID` address register holds bits 63:32. tt-metal masks it with `0x1000000F` (bits 35:32 and 60) because it packs addresses Wormhole-style into 36 bits. This program uses `0x13FFFFFF`: bits 57:32 and 60. Bits 59:58 and 63:61 stay clear, since they select other PCIe tile targets (the DBI is at `0xF800_0000_0000_0000`).
- **Address widths:** the driver gives Blackhole IOVAs up to 58 bits. Linux hands them out below 4 GiB first, and only switches to the top of the 58-bit range once that space runs out for the device. The driver puts NOC windows below 2^58.
