# DMA queue example

Host-to-Device DMA run by the kernel driver, through `TTDevice::create_dma_queue()`. The example writes one batch to the first DRAM core, reads it back and compares, then optionally measures throughput.

Blackhole only. Needs a driver with the DMA write command, and overwrites the DRAM it is pointed at. The source is allocated in whole 2 MiB pages, so it lands on hugepages when the host has free ones (`nr_hugepages`).

```bash
# One batch of 256 writes of 16 KiB, checked.
./build/examples/dma_queue_example/dma_queue_example --size 16384 --writes 256

# The same, then 4 such batches kept in flight for 3 seconds.
./build/examples/dma_queue_example/dma_queue_example --size 16384 --writes 256 --depth 4 --seconds 3
```

| Option | Default | Meaning |
|---|---|---|
| `--size` | 16384 | Bytes per write, a multiple of 4 |
| `--writes` | 256 | Writes per batch, laid out back to back from `--addr` |
| `--depth` | 1 | Batches kept in flight while measuring |
| `--seconds` | 0 | How long to measure; 0 only checks the data |
| `--addr` | 0x10000000 | First destination address |
