# Write-combining microbenchmark

Reproduces a host-side slowdown in writes through a write-combined (WC) TLB window on Blackhole: when another
instruction runs between the stores of one write, some 64 B lines in the first 1 KB of a 2 MB-aligned address stop
being write-combined. Each 4 B store then becomes its own PCIe write (~360 ns), so a 64 B line costs several
microseconds instead of a few hundred nanoseconds.

UMD's MMIO timeout guard reads the clock (`std::chrono::steady_clock::now()`) around every store in
`write32_to_device` and inside `memcpy_to_device`'s loops, so `write_aligned` and `write_block` hit this.

## Tests

- `MicrobenchmarkWcCombining.InstructionBetweenStores` maps a 2 MB WC TLB to L1 address 0 of the first Tensix core of
  chip 0 through tt-kmd-lib, with no UMD code in the write path. For each 64 B line in 0x0-0x7FF it times sixteen 4 B
  stores plus an `sfence`, with one instruction before each store, then lists the lines that took more than twice
  their column's median. It overwrites L1 0x0-0x7FF of that core.
- `MicrobenchmarkWcCombining.UmdWritePaths` times `IoWindow::write_aligned` and `IoWindow::write_block` (16 and 64 B,
  each followed by an `sfence`) at an affected line (0x80) and a normal one (0x40).

Both tests print tables and fail only if a readback mismatches. They run on x86-64 Blackhole hosts only.

## Running

Pin the process to the NUMA node of the chip under test, since a thread on the far socket changes the numbers:

```bash
cat /sys/class/tenstorrent/tenstorrent\!0/device/numa_node
numactl --cpunodebind=<node> --membind=<node> \
    ./build/test/umd/microbenchmark/umd_microbenchmark --gtest_filter=MicrobenchmarkWcCombining.*
```

## Results

Blackhole p150b, 2x AMD EPYC 9124 (Zen 4), KMD 2.9.0, one chip, thread pinned to the chip's NUMA node. ns per 64 B
line from `InstructionBetweenStores`:

| Before each 4 B store | Lines over 2x the median | Normal line | Affected line |
|---|---|---|---|
| nothing, `lfence` | none | 161-172 | - |
| `steady_clock::now()` | 0x0, 0x80, 0x100, 0x140, 0x1C0, 0x280, 0x2C0, 0x3C0 | ~459 | 1,818-2,173 |
| `rdtscp` | the same eight | ~414 | 1,798-2,009 |
| `lfence; rdtsc` | the same eight | ~418 | 1,800-2,014 |
| `rdtsc` | the same eight | ~183 | 477-1,197 |
| `rdpid` | 0x100 | ~172 | 869 |
| `rdrand` | 0x80, 0x1C0, 0x3C0, 0x7C0 | ~347 | 1,644-1,724 |
| `mfence`, `syscall(getpid)` | every line, equally | ~2,860 / ~10,100 | - |

`UmdWritePaths`, ns per write:

| Path | Bytes | 0x40 | 0x80 |
|---|---|---|---|
| `write_aligned` | 16 | 424 | 808 |
| `write_aligned` | 64 | 1,179 | 5,761 |
| `write_block` | 16 | 361 | 360 |
| `write_block` | 64 | 712 | 430 |

- Instructions that end write combining by definition (fences, serializing instructions, syscalls) slow every line.
  The address-specific effect shows only with the lighter instructions, and which lines it hits depends on the
  instruction.
- `write_block` 64 B at 0x40 is slower than at 0x80 here, unlike `write_aligned`; it runs right after the 0x80
  `write_aligned` loop. Whether the order of the measurements explains it is not known yet.
- Earlier standalone runs (KMD ioctls, TLB mapped with strict NoC ordering) slowed the same lines for each
  instruction on all 8 chips of the host, and on Tensix, DRISC and ERISC L1, GDDR and x280 DDR. A device core that
  timestamped the arrival of each 16 B chunk saw affected lines arrive one store at a time, so the host is not
  combining them. Bases 0x400 through 0x1FFC00 within a 2 MB block were not affected by a clock read.
- Not tested: Intel hosts, other AMD generations.
