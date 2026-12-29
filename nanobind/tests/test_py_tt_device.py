# SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
# SPDX-License-Identifier: Apache-2.0

import unittest
import tt_umd


class TestTTDevice(unittest.TestCase):
    def test_low_level_tt_device(self):
        pci_ids = tt_umd.PCIDevice.enumerate_devices()
        print("Devices found: ", pci_ids)
        if len(pci_ids) == 0:
            print("No PCI devices found.")
            return

        for pci_id in pci_ids:
            dev = tt_umd.TTDevice.create(pci_id)
            dev.set_power_state(tt_umd.TTDevice.PowerState.HIGH)
            dev.init_tt_device()
            print(
                f"TTDevice id {pci_id} has arch {dev.get_arch()} and board id {dev.get_board_id()}"
            )
            pci_info = tt_umd.PCIDevice.enumerate_devices_info()[
                dev.get_communication_device_id()
            ].pci_bdf
            print("pci bdf is ", pci_info)

            soc_descriptor = tt_umd.SocDescriptor(dev)
            tensix_core = soc_descriptor.get_cores(
                tt_umd.CoreType.TENSIX, tt_umd.CoordSystem.TRANSLATED
            )[0]

            # Test noc_read32
            val = dev.noc_read32(tensix_core.x, tensix_core.y, 0)
            print(
                f"Read value from device, core {tensix_core.x},{tensix_core.y} addr 0x0: {val}"
            )

            # Test noc_write32 and noc_read32
            original = dev.noc_read32(tensix_core.x, tensix_core.y, 0x100)
            test_val = (
                original + 0x12345678
            ) & 0xFFFFFFFF  # Add offset to ensure different value
            dev.noc_write32(tensix_core.x, tensix_core.y, 0x100, test_val)
            read_back = dev.noc_read32(tensix_core.x, tensix_core.y, 0x100)
            print(
                f"noc_write32/read32: original=0x{original:08x}, wrote 0x{test_val:08x}, read 0x{read_back:08x}"
            )
            self.assertEqual(
                read_back, test_val, "Read value should match written value"
            )
            dev.noc_write32(tensix_core.x, tensix_core.y, 0x100, original)  # Restore

            # Test noc_read and noc_write
            original_data = dev.noc_read(tensix_core.x, tensix_core.y, 0x200, 16)
            # Modify original data by XORing with a pattern to ensure it's different
            test_data = bytes([(b ^ 0xAA) for b in original_data])
            dev.noc_write(tensix_core.x, tensix_core.y, 0x200, test_data)
            read_data = dev.noc_read(tensix_core.x, tensix_core.y, 0x200, 16)
            print(f"noc_write/read: wrote {test_data.hex()}, read {read_data.hex()}")
            self.assertEqual(
                read_data, test_data, "Read data should match written data"
            )
            dev.noc_write(tensix_core.x, tensix_core.y, 0x200, original_data)  # Restore

            # Test noc_write with buffer-protocol inputs other than bytes
            # (bytearray and memoryview) and verify the read-back matches.
            try:
                bytearray_data = bytearray((b ^ 0x5A) for b in original_data)
                dev.noc_write(tensix_core.x, tensix_core.y, 0x200, bytearray_data)
                self.assertEqual(
                    dev.noc_read(
                        tensix_core.x, tensix_core.y, 0x200, len(bytearray_data)
                    ),
                    bytes(bytearray_data),
                    "noc_write with bytearray should round-trip",
                )

                memoryview_data = memoryview(bytes((b ^ 0x33) for b in original_data))
                dev.noc_write(tensix_core.x, tensix_core.y, 0x200, memoryview_data)
                self.assertEqual(
                    dev.noc_read(
                        tensix_core.x, tensix_core.y, 0x200, len(memoryview_data)
                    ),
                    bytes(memoryview_data),
                    "noc_write with memoryview should round-trip",
                )

                # A non-contiguous memoryview must be rejected (PyBUF_SIMPLE
                # requires C-contiguity) rather than silently writing wrong data.
                non_contiguous = memoryview(bytes(32))[::2]
                self.assertFalse(non_contiguous.contiguous)
                with self.assertRaises(BufferError):
                    dev.noc_write(tensix_core.x, tensix_core.y, 0x200, non_contiguous)
            finally:
                dev.noc_write(
                    tensix_core.x, tensix_core.y, 0x200, original_data
                )  # Restore

            # Test noc_read with buffer parameter
            buffer_size = 32
            buffer = bytearray(buffer_size)
            dev.noc_read(0, tensix_core.x, tensix_core.y, 0x300, buffer)
            print(f"noc_read with buffer: read {buffer.hex()}")

            # Verify buffer version matches the original version
            data_via_original = dev.noc_read(
                tensix_core.x, tensix_core.y, 0x300, buffer_size
            )
            self.assertEqual(
                bytes(buffer),
                data_via_original,
                "Buffer-based noc_read should match original noc_read",
            )
            print(f"noc_read buffer version verified against original version")

            # The buffer-based noc_read accepts any writable buffer-protocol
            # object, e.g. a memoryview over a bytearray.
            mv_buffer = bytearray(buffer_size)
            dev.noc_read(0, tensix_core.x, tensix_core.y, 0x300, memoryview(mv_buffer))
            self.assertEqual(
                bytes(mv_buffer),
                data_via_original,
                "memoryview-based noc_read should match original noc_read",
            )

            # A memoryview can target a sub-region of a larger bytearray that
            # does not start at offset 0. Only that region must be filled; the
            # surrounding bytes must stay untouched. The backing buffer is
            # prefilled with a sentinel so the untouched-region checks hold
            # regardless of the actual device contents.
            region_offset = 8
            region_size = 16
            sentinel = 0xAB
            backing = bytearray([sentinel]) * buffer_size
            region = memoryview(backing)[region_offset : region_offset + region_size]
            dev.noc_read(0, tensix_core.x, tensix_core.y, 0x300, region)
            self.assertEqual(
                bytes(backing[region_offset : region_offset + region_size]),
                data_via_original[:region_size],
                "memoryview sub-region should be filled from the device",
            )
            self.assertEqual(
                bytes(backing[:region_offset]),
                bytes([sentinel]) * region_offset,
                "bytes before the memoryview region must be untouched",
            )
            self.assertEqual(
                bytes(backing[region_offset + region_size :]),
                bytes([sentinel]) * (buffer_size - region_offset - region_size),
                "bytes after the memoryview region must be untouched",
            )

            # A read-only buffer (e.g. bytes) cannot be filled and must be
            # rejected with a BufferError rather than silently discarding the
            # device data.
            with self.assertRaises(BufferError):
                # Deliberately wrong type: the stub only accepts writable buffers.
                dev.noc_read(  # type: ignore[call-overload]
                    0, tensix_core.x, tensix_core.y, 0x300, bytes(buffer_size)
                )
            dev.set_power_state(tt_umd.TTDevice.PowerState.LOW)

    def test_register_write_read(self):
        pci_ids = tt_umd.PCIDevice.enumerate_devices()
        if len(pci_ids) == 0:
            print("No PCI devices found.")
            return

        registers = bytes.fromhex("78563412efbeaddeefcdab8967452301")
        for pci_id in pci_ids:
            dev = tt_umd.TTDevice.create(pci_id)
            dev.set_power_state(tt_umd.TTDevice.PowerState.HIGH)
            dev.init_tt_device()
            tensix_core = tt_umd.SocDescriptor(dev).get_cores(
                tt_umd.CoreType.TENSIX, tt_umd.CoordSystem.TRANSLATED
            )[0]

            # L1 accepts 32-bit accesses, so it stands in for registers the test can safely overwrite.
            original = dev.noc_read(tensix_core.x, tensix_core.y, 0x1000, 16)
            try:
                dev.write_to_device_reg(tensix_core.x, tensix_core.y, 0x1000, registers)
                self.assertEqual(
                    dev.read_from_device_reg(tensix_core.x, tensix_core.y, 0x1000, 16),
                    registers,
                )
                self.assertEqual(
                    dev.noc_read(tensix_core.x, tensix_core.y, 0x1000, 16), registers
                )
            finally:
                dev.noc_write(tensix_core.x, tensix_core.y, 0x1000, original)
            dev.set_power_state(tt_umd.TTDevice.PowerState.LOW)

    def test_register_access_rejects_unaligned_access(self):
        pci_ids = tt_umd.PCIDevice.enumerate_devices()
        if len(pci_ids) == 0:
            print("No PCI devices found.")
            return

        for pci_id in pci_ids:
            dev = tt_umd.TTDevice.create(pci_id)
            dev.set_power_state(tt_umd.TTDevice.PowerState.HIGH)
            dev.init_tt_device()
            tensix_core = tt_umd.SocDescriptor(dev).get_cores(
                tt_umd.CoreType.TENSIX, tt_umd.CoordSystem.TRANSLATED
            )[0]

            with self.assertRaises(tt_umd.error.UmdBaseException):
                dev.read_from_device_reg(tensix_core.x, tensix_core.y, 0x1002, 4)
            with self.assertRaises(tt_umd.error.UmdBaseException):
                dev.write_to_device_reg(tensix_core.x, tensix_core.y, 0x1000, bytes(6))
            dev.set_power_state(tt_umd.TTDevice.PowerState.LOW)

    def test_dma_tt_device(self):
        pci_ids = tt_umd.PCIDevice.enumerate_devices()
        print("Devices found: ", pci_ids)
        if len(pci_ids) == 0:
            print("No PCI devices found.")
            return

        for pci_id in pci_ids:
            dev = tt_umd.TTDevice.create(pci_id)
            dev.set_power_state(tt_umd.TTDevice.PowerState.HIGH)
            dev.init_tt_device()
            if dev.is_remote():
                print(f"Skipping remote device {pci_id} for DMA test")
                dev.set_power_state(tt_umd.TTDevice.PowerState.LOW)
                continue

            # On Blackhole, dma_read_from_device is not supported; fall back to noc_read.
            read_fn = (
                dev.noc_read
                if dev.get_arch() == tt_umd.ARCH.BLACKHOLE
                else dev.dma_read_from_device
            )

            soc_descriptor = tt_umd.SocDescriptor(dev)
            tensix_core = soc_descriptor.get_cores(
                tt_umd.CoreType.TENSIX, tt_umd.CoordSystem.TRANSLATED
            )[0]

            # Test noc_read32
            val = int.from_bytes(
                read_fn(tensix_core.x, tensix_core.y, 0, 4),
                byteorder="little",
            )
            print(
                f"Read value from device, core {tensix_core.x},{tensix_core.y} addr 0x0: {val}"
            )

            # Test noc_write32 and noc_read32
            original = int.from_bytes(
                read_fn(tensix_core.x, tensix_core.y, 0x100, 4),
                byteorder="little",
            )
            test_val = (
                original + 0x12345678
            ) & 0xFFFFFFFF  # Add offset to ensure different value
            dev.dma_write_to_device(
                tensix_core.x,
                tensix_core.y,
                0x100,
                test_val.to_bytes(4, byteorder="little"),
            )
            read_back = int.from_bytes(
                read_fn(tensix_core.x, tensix_core.y, 0x100, 4),
                byteorder="little",
            )
            print(
                f"noc_write32/read32: original=0x{original:08x}, wrote 0x{test_val:08x}, read 0x{read_back:08x}"
            )
            self.assertEqual(
                read_back, test_val, "Read value should match written value"
            )
            dev.dma_write_to_device(
                tensix_core.x,
                tensix_core.y,
                0x100,
                original.to_bytes(4, byteorder="little"),
            )  # Restore

            # Test noc_read and noc_write
            original_data = read_fn(tensix_core.x, tensix_core.y, 0x200, 16)
            # Modify original data by XORing with a pattern to ensure it's different
            test_data = bytes([(b ^ 0xAA) for b in original_data])
            dev.dma_write_to_device(tensix_core.x, tensix_core.y, 0x200, test_data)
            read_data = read_fn(tensix_core.x, tensix_core.y, 0x200, 16)
            print(f"noc_write/read: wrote {test_data.hex()}, read {read_data.hex()}")
            self.assertEqual(
                read_data, test_data, "Read data should match written data"
            )
            dev.dma_write_to_device(
                tensix_core.x, tensix_core.y, 0x200, original_data
            )  # Restore

            # Test noc_read with buffer parameter
            buffer_size = 32
            buffer = bytearray(buffer_size)
            read_fn(0, tensix_core.x, tensix_core.y, 0x300, buffer)
            print(f"noc_read with buffer: read {buffer.hex()}")

            # Verify buffer version matches the original version
            data_via_original = read_fn(
                tensix_core.x, tensix_core.y, 0x300, buffer_size
            )
            self.assertEqual(
                bytes(buffer),
                data_via_original,
                "Buffer-based noc_read should match original noc_read",
            )
            print(f"noc_read buffer version verified against original version")

            # The buffer-based read accepts any writable buffer-protocol object,
            # e.g. a memoryview over a bytearray.
            mv_buffer = bytearray(buffer_size)
            read_fn(0, tensix_core.x, tensix_core.y, 0x300, memoryview(mv_buffer))
            self.assertEqual(
                bytes(mv_buffer),
                data_via_original,
                "memoryview-based read should match original read",
            )

            # A read-only buffer (e.g. bytes) cannot be filled and must be
            # rejected with a BufferError.
            with self.assertRaises(BufferError):
                # Deliberately wrong type: the stub only accepts writable buffers.
                read_fn(  # type: ignore[call-overload]
                    0, tensix_core.x, tensix_core.y, 0x300, bytes(buffer_size)
                )
            dev.set_power_state(tt_umd.TTDevice.PowerState.LOW)

    def test_remote_tt_device(self):
        cluster_descriptor, umd_tt_devices = tt_umd.TopologyDiscovery.discover()
        for chip in cluster_descriptor.get_chips_local_first(
            cluster_descriptor.get_all_chips()
        ):
            if cluster_descriptor.is_chip_mmio_capable(chip):
                print(f"Chip MMIO capable: {chip}")
                # Verify that MMIO capable device is not remote
                self.assertFalse(
                    umd_tt_devices[chip].is_remote(),
                    f"MMIO capable device {chip} should not be remote",
                )
            else:
                closest_mmio = cluster_descriptor.get_closest_mmio_capable_chip(chip)
                print(f"Chip remote: {chip}, closest MMIO capable chip: {closest_mmio}")
                # Verify that remote device is actually remote
                self.assertTrue(
                    umd_tt_devices[chip].is_remote(),
                    f"Remote device {chip} should be remote",
                )

            tt_device = umd_tt_devices[chip]
            soc_descriptor = tt_umd.SocDescriptor(tt_device)
            tensix_core = soc_descriptor.get_cores(
                tt_umd.CoreType.TENSIX, tt_umd.CoordSystem.TRANSLATED
            )[0]
            val = tt_device.noc_read32(tensix_core.x, tensix_core.y, 0)
            print(
                f"Read value from device {chip}, core {tensix_core.x},{tensix_core.y} addr 0x0: {val}"
            )

    def test_read_kmd_version(self):
        # Test reading KMD version
        kmd_version = tt_umd.PCIDevice.read_kmd_version()
        print(f"\nKMD version: {kmd_version.to_string()}")
        print(f"  Major: {kmd_version.major}")
        print(f"  Minor: {kmd_version.minor}")
        print(f"  Patch: {kmd_version.patch}")

    def test_arc_msg(self):
        pci_ids = tt_umd.PCIDevice.enumerate_devices()
        print("Devices found: ", pci_ids)
        if len(pci_ids) == 0:
            print("No PCI devices found.")
            return

        for dev_id in pci_ids:
            dev = tt_umd.TTDevice.create(dev_id)
            dev.set_power_state(tt_umd.TTDevice.PowerState.HIGH)
            dev.init_tt_device()
            arch = dev.get_arch()
            print(f"Testing arc_msg on device {dev_id} with arch {arch}")

            # Send TEST message with args 0x1234 and 0x5678
            exit_code, return_3, return_4 = dev.arc_msg(
                0x90, True, [0x1234, 0x5678], 1000
            )
            print(
                f"arc_msg result: exit_code={exit_code:#x}, return_3={return_3:#x}, return_4={return_4:#x}"
            )
            self.assertEqual(exit_code, 0, "arc_msg should succeed")
            dev.set_power_state(tt_umd.TTDevice.PowerState.LOW)

    def test_noc_id_argument(self):
        """Every TTDevice I/O method accepts a trailing noc_id."""
        pci_ids = tt_umd.PCIDevice.enumerate_devices()
        if len(pci_ids) == 0:
            print("No PCI devices found.")
            return

        noc0 = tt_umd.NocId.NOC0
        for pci_id in pci_ids:
            dev = tt_umd.TTDevice.create(pci_id)
            dev.set_power_state(tt_umd.TTDevice.PowerState.HIGH)
            dev.init_tt_device()
            tensix_core = tt_umd.SocDescriptor(dev).get_cores(
                tt_umd.CoreType.TENSIX, tt_umd.CoordSystem.TRANSLATED
            )[0]
            x, y = tensix_core.x, tensix_core.y

            # L1 stands in for registers the test can safely overwrite; the original contents are restored.
            original = dev.noc_read(x, y, 0x1000, 4)
            try:
                dev.noc_write32(x, y, 0x1000, 0x1234, noc_id=noc0)
                self.assertEqual(dev.noc_read32(x, y, 0x1000, noc_id=noc0), 0x1234)
                dev.noc_write(x, y, 0x1000, b"\x01\x02\x03\x04", noc_id=noc0)
                self.assertEqual(
                    dev.noc_read(x, y, 0x1000, 4, noc_id=noc0), b"\x01\x02\x03\x04"
                )
                buffer = bytearray(4)
                dev.noc_read(x, y, 0x1000, buffer, noc_id=noc0)
                self.assertEqual(buffer, b"\x01\x02\x03\x04")
                dev.write_to_device_reg(x, y, 0x1000, b"\x05\x06\x07\x08", noc_id=noc0)
                self.assertEqual(
                    dev.read_from_device_reg(x, y, 0x1000, 4, noc_id=noc0),
                    b"\x05\x06\x07\x08",
                )
                # TEST (0x90) increments arg0 on Blackhole; only check success since Wormhole packs its args.
                exit_code, _, _ = dev.arc_msg(0x90, args=[1], noc_id=noc0)
                self.assertEqual(exit_code, 0)

                # DMA is only available on local devices, and Blackhole has no DMA read.
                if not dev.is_remote():
                    dma_data = b"\x09\x0a\x0b\x0c"
                    dev.dma_write_to_device(x, y, 0x1000, dma_data, noc_id=noc0)
                    if dev.get_arch() != tt_umd.ARCH.BLACKHOLE:
                        self.assertEqual(
                            dev.dma_read_from_device(x, y, 0x1000, 4, noc_id=noc0),
                            dma_data,
                        )
                        dma_buffer = bytearray(4)
                        dev.dma_read_from_device(x, y, 0x1000, dma_buffer, noc_id=noc0)
                        self.assertEqual(dma_buffer, dma_data)
                    else:
                        self.assertEqual(dev.noc_read(x, y, 0x1000, 4), dma_data)
            finally:
                dev.noc_write(x, y, 0x1000, original)
            dev.set_power_state(tt_umd.TTDevice.PowerState.LOW)

    def test_arc_msg_test_increment(self):
        """TEST (0x90) increments arg0 and returns it. Verifies arg passing and return values."""
        pci_ids = tt_umd.PCIDevice.enumerate_devices()
        if len(pci_ids) == 0:
            print("No PCI devices found.")
            return

        for dev_id in pci_ids:
            dev = tt_umd.TTDevice.create(dev_id)
            dev.set_power_state(tt_umd.TTDevice.PowerState.HIGH)
            dev.init_tt_device()
            arch = dev.get_arch()
            print(f"Testing arc_msg TEST increment on device {dev_id} with arch {arch}")

            # Wormhole accepts only two arguments. And both are passed packed into a single uint32 value.
            # What that means, is that the returned uint32 will contain both.
            # On blackhole with new arc msg protocol, we have up to 7 arguments each being uint32. So the
            # test message will only take the actual first argument into consideration.
            # The TEST message just increments the arg passed.
            random_arg = 42
            default_arg_1 = 0xFFFF
            expected_value = (
                random_arg
                + 1
                + (default_arg_1 << 16 if arch == tt_umd.ARCH.WORMHOLE_B0 else 0)
            )
            exit_code, return_3, return_4 = dev.arc_msg(0x90, args=[random_arg])
            print(f"exit_code={exit_code:#x}, return_3={return_3:#x}")
            self.assertEqual(exit_code, 0)
            self.assertEqual(return_3, expected_value)
            dev.set_power_state(tt_umd.TTDevice.PowerState.LOW)

    def test_get_chip_info(self):
        """Test get_chip_info method."""
        pci_ids = tt_umd.PCIDevice.enumerate_devices()
        if len(pci_ids) == 0:
            print("No PCI devices found. Skipping test.")
            return

        for pci_id in pci_ids:
            dev = tt_umd.TTDevice.create(pci_id)
            dev.set_power_state(tt_umd.TTDevice.PowerState.HIGH)
            dev.init_tt_device()

            chip_info = dev.get_chip_info()
            print(f"\n=== ChipInfo for device {pci_id} ===")
            print(f"  noc_translation_enabled: {chip_info.noc_translation_enabled}")
            print(f"  board_type: {chip_info.board_type}")
            print(f"  board_id: {chip_info.board_id}")
            print(f"  asic_location: {chip_info.asic_location}")
            print(f"  harvesting_masks:")
            print(
                f"    tensix_harvesting_mask: {chip_info.harvesting_masks.tensix_harvesting_mask}"
            )
            print(
                f"    dram_harvesting_mask: {chip_info.harvesting_masks.dram_harvesting_mask}"
            )
            print(
                f"    eth_harvesting_mask: {chip_info.harvesting_masks.eth_harvesting_mask}"
            )
            print(
                f"    pcie_harvesting_mask: {chip_info.harvesting_masks.pcie_harvesting_mask}"
            )
            print(
                f"    l2cpu_harvesting_mask: {chip_info.harvesting_masks.l2cpu_harvesting_mask}"
            )
            dev.set_power_state(tt_umd.TTDevice.PowerState.LOW)

    def test_use_noc1(self):
        """Test device access routed on NOC1 through the noc_id argument."""
        pci_ids = tt_umd.PCIDevice.enumerate_devices()
        if len(pci_ids) == 0:
            print("No PCI devices found. Skipping test.")
            return

        # The thread stays on NOC0, so only the noc_id argument puts these calls on NOC1.
        noc_id = tt_umd.NocId.NOC1

        # Perform basic read/write operations to verify NOC1 works
        for pci_id in pci_ids:
            dev = tt_umd.TTDevice.create(pci_id)
            dev.set_power_state(tt_umd.TTDevice.PowerState.HIGH, noc_id=noc_id)
            dev.init_tt_device(noc_id=noc_id)
            print(
                f"TTDevice id {pci_id} has arch {dev.get_arch()} and board id {dev.get_board_id()}"
            )
            pci_info = tt_umd.PCIDevice.enumerate_devices_info()[
                dev.get_communication_device_id()
            ].pci_bdf
            print("pci bdf is ", pci_info)

            soc_descriptor = tt_umd.SocDescriptor(dev)
            tensix_core = soc_descriptor.get_cores(
                tt_umd.CoreType.TENSIX, tt_umd.CoordSystem.TRANSLATED
            )[0]

            # Test noc_read and noc_write
            original_data = dev.noc_read(
                tensix_core.x, tensix_core.y, 0x200, 16, noc_id=noc_id
            )
            # Modify original data by XORing with a pattern to ensure it's different
            test_data = bytes([(b ^ 0x55) for b in original_data])
            dev.noc_write(tensix_core.x, tensix_core.y, 0x200, test_data, noc_id=noc_id)
            read_data = dev.noc_read(
                tensix_core.x, tensix_core.y, 0x200, 16, noc_id=noc_id
            )
            print(f"noc_write/read: wrote {test_data.hex()}, read {read_data.hex()}")
            self.assertEqual(
                read_data, test_data, "Read data should match written data"
            )
            dev.noc_write(
                tensix_core.x, tensix_core.y, 0x200, original_data, noc_id=noc_id
            )  # Restore
            dev.set_power_state(tt_umd.TTDevice.PowerState.LOW, noc_id=noc_id)

    def test_omitted_noc_follows_thread_noc(self):
        """Without noc_id, device access goes out on the NOC selected with set_thread_noc_id().

        The access uses NOC1 coordinates, as tt-exalens does, so sending it over NOC0 would reach a
        different core and the data would not match what was written over NOC0.
        """
        pci_ids = tt_umd.PCIDevice.enumerate_devices()
        if len(pci_ids) == 0:
            print("No PCI devices found. Skipping test.")
            return

        for pci_id in pci_ids:
            dev = tt_umd.TTDevice.create(pci_id)
            # Blackhole translates coordinates on both NOCs alike, so no coordinate reaches a different
            # core per NOC and the check could not tell which NOC carried the access.
            if dev.get_arch() == tt_umd.ARCH.BLACKHOLE:
                print(f"Skipping Blackhole device {pci_id}")
                continue
            dev.set_power_state(tt_umd.TTDevice.PowerState.HIGH)
            dev.init_tt_device()
            soc_descriptor = tt_umd.SocDescriptor(dev)
            core_noc0 = soc_descriptor.get_cores(
                tt_umd.CoreType.TENSIX, tt_umd.CoordSystem.NOC0
            )[0]
            core_noc1 = soc_descriptor.translate_coord_to(
                core_noc0, tt_umd.CoordSystem.NOC1
            )
            noc0 = tt_umd.NocId.NOC0

            original_data = dev.noc_read(
                core_noc0.x, core_noc0.y, 0x200, 16, noc_id=noc0
            )
            written_over_noc0 = bytes(b ^ 0x55 for b in original_data)
            written_over_thread_noc = bytes(b ^ 0xAA for b in original_data)
            dev.noc_write(
                core_noc0.x, core_noc0.y, 0x200, written_over_noc0, noc_id=noc0
            )

            tt_umd.set_thread_noc_id(tt_umd.NocId.NOC1)
            try:
                read_over_thread_noc = dev.noc_read(core_noc1.x, core_noc1.y, 0x200, 16)
                dev.noc_write(core_noc1.x, core_noc1.y, 0x200, written_over_thread_noc)
            finally:
                tt_umd.set_thread_noc_id(noc0)

            read_over_noc0 = dev.noc_read(
                core_noc0.x, core_noc0.y, 0x200, 16, noc_id=noc0
            )
            dev.noc_write(
                core_noc0.x, core_noc0.y, 0x200, original_data, noc_id=noc0
            )  # Restore
            dev.set_power_state(tt_umd.TTDevice.PowerState.LOW)
            self.assertEqual(read_over_thread_noc, written_over_noc0)
            self.assertEqual(read_over_noc0, written_over_thread_noc)

    def test_sigbus_exception_type_binding(self):
        """
        Verifies that the C++ SigbusError is correctly mapped to a Python type
        and can be caught specifically.
        """
        # Verify that we can catch the specific type
        with self.assertRaises(tt_umd.SigbusError) as cm:
            tt_umd.raise_sigbus_error_for_testing()

        # Verify the message passed through
        self.assertIn("This is a test exception from C++", str(cm.exception))

    def test_device_timeout_exception_type_binding(self):
        """
        Verifies that the C++ DeviceTimeoutError maps to a Python type that can be caught
        specifically, and is also catchable as the base UmdBaseException.
        """
        # It can be caught as its own specific type.
        with self.assertRaises(tt_umd.error.DeviceTimeoutError):
            tt_umd.error.raise_device_timeout_error_for_testing()

        # It is a subclass of the base UMD exception, so the base catches it too.
        with self.assertRaises(tt_umd.error.UmdBaseException):
            tt_umd.error.raise_device_timeout_error_for_testing()

    def test_hang_detection_api(self):
        """Verify HangAction enum and hang detection methods on a healthy device."""
        # Enum is reachable and has distinct members.
        self.assertNotEqual(
            tt_umd.TTDevice.HangAction.Throw,
            tt_umd.TTDevice.HangAction.ReturnValue,
        )

        pci_ids = tt_umd.PCIDevice.enumerate_devices()
        if len(pci_ids) == 0:
            print("No PCI devices found.")
            return

        for pci_id in pci_ids:
            dev = tt_umd.TTDevice.create(pci_id)
            dev.set_power_state(tt_umd.TTDevice.PowerState.HIGH)
            dev.init_tt_device()

            if dev.is_remote():
                print(f"Skipping remote device {pci_id}")
                dev.set_power_state(tt_umd.TTDevice.PowerState.LOW)
                continue

            # A healthy device should return False for all hang checks.
            self.assertFalse(
                dev.is_bus_hung(action=tt_umd.TTDevice.HangAction.ReturnValue)
            )
            for noc in [tt_umd.NocId.NOC0, tt_umd.NocId.NOC1]:
                self.assertFalse(
                    dev.is_noc_hung(
                        noc=noc, action=tt_umd.TTDevice.HangAction.ReturnValue
                    )
                )

            dev.set_power_state(tt_umd.TTDevice.PowerState.LOW)

    def test_write_to_core_range(self):
        pci_ids = tt_umd.PCIDevice.enumerate_devices()
        if len(pci_ids) == 0:
            print("No PCI devices found.")
            return

        data = bytes.fromhex("efbeadde78563412")
        for pci_id in pci_ids:
            dev = tt_umd.TTDevice.create(pci_id)
            dev.set_power_state(tt_umd.TTDevice.PowerState.HIGH)
            dev.init_tt_device()
            start = tt_umd.SocDescriptor(dev).get_cores(
                tt_umd.CoreType.TENSIX, tt_umd.CoordSystem.TRANSLATED
            )[0]

            # Translated Tensix coordinates are contiguous, so the core right of the first one is Tensix too.
            dev.write_to_core_range(
                start.x, start.y, start.x + 1, start.y, 0x1000, data
            )
            self.assertEqual(dev.noc_read(start.x, start.y, 0x1000, 8), data)
            self.assertEqual(dev.noc_read(start.x + 1, start.y, 0x1000, 8), data)
            dev.set_power_state(tt_umd.TTDevice.PowerState.LOW)

    def test_write_to_core_range_reaches_every_tensix_core(self):
        pci_ids = tt_umd.PCIDevice.enumerate_devices()
        if len(pci_ids) == 0:
            print("No PCI devices found.")
            return

        data = bytes.fromhex("0df0feca0dd0edfe")
        for pci_id in pci_ids:
            dev = tt_umd.TTDevice.create(pci_id)
            dev.set_power_state(tt_umd.TTDevice.PowerState.HIGH)
            dev.init_tt_device()
            tensix_cores = tt_umd.SocDescriptor(dev).get_cores(
                tt_umd.CoreType.TENSIX, tt_umd.CoordSystem.TRANSLATED
            )

            dev.write_to_core_range(0x1000, data)
            for core in (tensix_cores[0], tensix_cores[-1]):
                self.assertEqual(dev.noc_read(core.x, core.y, 0x1000, 8), data)
            dev.set_power_state(tt_umd.TTDevice.PowerState.LOW)

    def test_assert_risc_reset(self):
        pci_ids = tt_umd.PCIDevice.enumerate_devices()
        if len(pci_ids) == 0:
            print("No PCI devices found.")
            return

        for pci_id in pci_ids:
            dev = tt_umd.TTDevice.create(pci_id)
            # Blackhole gates Tensix in low power, where touching its reset register hangs the NOC.
            dev.set_power_state(tt_umd.TTDevice.PowerState.HIGH)
            dev.init_tt_device()
            # The first unharvested Tensix, which exists on every arch and harvesting pattern.
            core = tt_umd.SocDescriptor(dev).get_cores(
                tt_umd.CoreType.TENSIX, tt_umd.CoordSystem.TRANSLATED
            )[0]

            # Only asserting: deasserting would start RISCs with no program loaded.
            dev.assert_risc_reset(core, tt_umd.RiscType.ALL_TENSIX)
            state = dev.get_risc_reset_state(core.x, core.y)
            self.assertEqual(
                state & tt_umd.RiscType.ALL_TENSIX, tt_umd.RiscType.ALL_TENSIX
            )
            dev.set_power_state(tt_umd.TTDevice.PowerState.LOW)
