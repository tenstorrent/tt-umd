// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/system_memory/sysmem_buffer.hpp"
#include "tt-umd/system_memory/system_memory_allocator.hpp"
#include "tt-umd/tt_device/dma_queue.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/power_state.hpp"

using namespace tt;
using namespace tt::umd;
using Clock = std::chrono::steady_clock;

struct Options {
    uint64_t size = 16384;
    uint64_t writes = 256;
    uint64_t depth = 1;
    uint64_t seconds = 0;
    uint64_t addr = 0x10000000;
};

constexpr uint64_t HUGEPAGE = 2ULL << 20;

static Options parse_options(int argc, char* argv[]) {
    Options options;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string name = argv[i];
        const uint64_t value = std::strtoull(argv[i + 1], nullptr, 0);
        if (name == "--size") {
            options.size = value;
        } else if (name == "--writes") {
            options.writes = value;
        } else if (name == "--depth") {
            options.depth = value;
        } else if (name == "--seconds") {
            options.seconds = value;
        } else if (name == "--addr") {
            options.addr = value;
        } else {
            std::cerr << "Unknown option " << name << std::endl;
            std::exit(2);
        }
    }
    options.depth = std::max<uint64_t>(options.depth, 1);
    return options;
}

// Waits until at least one batch finishes and returns the tags of those that did.
static std::vector<uint64_t> wait_for_batches(DmaQueue& queue) {
    std::vector<DmaCompletion> completions;
    while (completions.empty()) {
        completions = queue.wait(std::chrono::seconds(1));
    }
    std::vector<uint64_t> tags;
    for (const DmaCompletion& completion : completions) {
        if (completion.error != 0) {
            std::cerr << "Batch " << completion.tag << " failed: " << std::strerror(completion.error) << std::endl;
            std::exit(1);
        }
        tags.push_back(completion.tag);
    }
    return tags;
}

int main(int argc, char* argv[]) {
    const Options options = parse_options(argc, argv);
    const uint64_t batch_bytes = options.size * options.writes;
    // Whole 2 MiB pages, so the allocator can back the source with hugepages when the host has them.
    const uint64_t source_bytes = (batch_bytes + HUGEPAGE - 1) / HUGEPAGE * HUGEPAGE;

    std::vector<int> pci_devices = PCIDevice::enumerate_devices();
    if (pci_devices.empty()) {
        std::cerr << "No devices found" << std::endl;
        return 1;
    }
    std::unique_ptr<TTDevice> device = create_tt_device(pci_devices[0]);
    device->init_tt_device();
    // The device is clock gated while idle; request power before touching its memory.
    device->set_power_state(PowerState::HIGH);
    const CoreCoord core = device->get_soc_descriptor().get_cores(CoreType::DRAM, CoordSystem::TRANSLATED).at(0);

    // The source must be memory pinned for this device; the allocator's buffers are.
    std::unique_ptr<SysmemBuffer> source = device->get_system_memory_allocator()->allocate_buffer(source_bytes);
    auto* source_data = static_cast<uint32_t*>(source->get_va());
    std::mt19937 random(Clock::now().time_since_epoch().count());
    std::generate_n(source_data, batch_bytes / sizeof(uint32_t), random);

    std::unique_ptr<DmaQueue> queue = device->create_dma_queue();

    std::vector<DmaWrite> batch(options.writes);
    for (uint64_t i = 0; i < options.writes; i++) {
        batch[i].src_iova = source->get_iova(i * options.size);
        batch[i].dst_addr = options.addr + i * options.size;
        batch[i].size = options.size;
        batch[i].core = core;
    }

    // submit() returns at once; the batch's one completion comes from wait().
    queue->submit(batch, /*tag=*/0);
    wait_for_batches(*queue);

    std::vector<uint8_t> read_back(batch_bytes);
    device->read_from_device(read_back.data(), core, options.addr, batch_bytes);
    if (std::memcmp(read_back.data(), source_data, batch_bytes) != 0) {
        std::cerr << "Data mismatch" << std::endl;
        return 1;
    }
    std::cout << "Data check passed: " << options.writes << " writes of " << options.size << " bytes" << std::endl;

    if (options.seconds == 0) {
        return 0;
    }

    // Keep `depth` batches in flight; a batch's slot is its tag.
    std::vector<Clock::time_point> submitted(options.depth);
    std::vector<double> latencies_us;
    const Clock::time_point start = Clock::now();
    const Clock::time_point end = start + std::chrono::seconds(options.seconds);
    for (uint64_t slot = 0; slot < options.depth; slot++) {
        submitted[slot] = Clock::now();
        queue->submit(batch, slot);
    }
    for (uint64_t in_flight = options.depth; in_flight > 0;) {
        for (uint64_t slot : wait_for_batches(*queue)) {
            const Clock::time_point now = Clock::now();
            latencies_us.push_back(std::chrono::duration<double, std::micro>(now - submitted[slot]).count());
            if (now < end) {
                submitted[slot] = now;
                queue->submit(batch, slot);
            } else {
                in_flight--;
            }
        }
    }
    const double elapsed_s = std::chrono::duration<double>(Clock::now() - start).count();

    std::sort(latencies_us.begin(), latencies_us.end());
    const auto batches = static_cast<double>(latencies_us.size());
    std::cout << "Throughput: " << batches * static_cast<double>(batch_bytes) / elapsed_s / 1e9 << " GB/s, "
              << elapsed_s * 1e6 / batches << " us per batch; submit to completion median "
              << latencies_us[latencies_us.size() / 2] << " us, p99 " << latencies_us[latencies_us.size() * 99 / 100]
              << " us" << std::endl;
    return 0;
}
