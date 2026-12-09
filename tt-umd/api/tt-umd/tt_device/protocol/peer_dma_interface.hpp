/*
 * SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/xy_pair.hpp"

namespace tt::umd {

/**
 * @brief A range of one device's core memory that another device (the initiator) reaches over peer-to-peer PCIe.
 *
 * Owns the target's window and the initiator's mapping of it, and outlives the TTDevices that created it.
 * Destruction removes the initiator's mapping before releasing the window. Drain the initiator's traffic before
 * destroying it, and destroy it before resetting either device: a crash or reset releases both in no fixed order.
 */
class PeerWindow {
public:
    virtual ~PeerWindow() = default;

    PeerWindow(const PeerWindow &) = delete;
    PeerWindow &operator=(const PeerWindow &) = delete;
    PeerWindow(PeerWindow &&) = delete;
    PeerWindow &operator=(PeerWindow &&) = delete;

    /**
     * @return Where the initiator reaches the range: its NOC traffic to its own PCIe core at
     * [get_address(), get_address() + size) lands in [addr, addr + size) of the target core.
     */
    virtual uint64_t get_address() const = 0;

    /**
     * @brief Aims the window at another core or address, still reached at get_address().
     *
     * Drain the initiator's traffic first: traffic in flight lands wherever the window points when it arrives.
     *
     * @param target One core in translated coordinates, with a NOC, and with WindowFlags::Bidirectional or
     * WindowFlags::UnicastWrite as its only flag. Its address must keep the current offset within the window (on
     * Blackhole, within its 2 MiB block), since the mapping covers a fixed part of it.
     * @param ordering Ordering of the initiator's transactions through the window.
     * @throws error::RuntimeError if @p target breaks these rules or the kernel driver cannot aim the window. After
     * a throw, where the window points is unknown until a later configure() succeeds.
     */
    virtual void configure(const TargetIoWindowConfig &target, IoOrdering ordering) = 0;

protected:
    PeerWindow() = default;
};

/**
 * @brief Peer device access to device memory, such as an RDMA NIC reading from or writing into it directly.
 *
 * Optional: available only on devices whose transport can hand a memory window to a peer.
 */
class PeerDmaInterface {
public:
    virtual ~PeerDmaInterface() = default;

    /**
     * @brief Exports a device memory window as a Linux dma-buf file descriptor a peer device can DMA to and from.
     *
     * @param core Core to target.
     * @param addr Address within the core the window starts at; must be host-page-aligned.
     * @param size Number of bytes to export; must be host-page-aligned and non-zero. The dma-buf is
     * exactly this long.
     * @param ordering Ordering of the peer's transactions through the window.
     * @param noc_id NOC to route the peer's traffic over.
     * @return int The dma-buf fd; the caller owns it and must close() it.
     */
    virtual int export_window(tt_xy_pair core, uint64_t addr, size_t size, IoOrdering ordering, NocId noc_id) = 0;

    /**
     * @brief Makes a device memory range reachable by another Tenstorrent device over peer-to-peer PCIe.
     *
     * @param device_id PCIe device number (/dev/tenstorrent/<device_id>) of the initiator, the device that will
     * reach the range. It must be a different device than this one, of the same architecture, with its own PCIe link.
     * @param core Core to target.
     * @param addr Start of the range within the core; host-page-aligned.
     * @param size Bytes to make reachable; host-page-aligned, non-zero, and within one window this device can map
     * for a peer (on Blackhole, one 2 MiB-aligned 2 MiB block).
     * @param ordering Ordering of the initiator's transactions through the window.
     * @param noc_id NOC to route the initiator's traffic over.
     * @param flags The traffic the window carries: WindowFlags::Bidirectional, or WindowFlags::UnicastWrite for a
     * window the initiator only writes through, which keeps those writes to the target ordered against each other.
     * The initiator must never read through a UnicastWrite window: the read would travel on the writes' static VC,
     * and on Blackhole reads and writes on one static VC can crash the host.
     * @return The window; see PeerWindow for its lifetime.
     * @throws error::RuntimeError if this device cannot map windows for a peer, @p device_id is not another device
     * of the same architecture, the range breaks these rules, @p flags is neither of those two, or the kernel driver
     * cannot provide or map the window.
     */
    virtual std::unique_ptr<PeerWindow> export_window_to_device(
        int device_id,
        tt_xy_pair core,
        uint64_t addr,
        size_t size,
        IoOrdering ordering,
        NocId noc_id,
        WindowFlags flags) = 0;
};

}  // namespace tt::umd
