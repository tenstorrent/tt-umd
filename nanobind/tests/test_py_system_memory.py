# SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
# SPDX-License-Identifier: Apache-2.0

import unittest
import tt_umd


class TestSystemMemory(unittest.TestCase):
    def setUp(self):
        pci_ids = tt_umd.PCIDevice.enumerate_devices()
        if len(pci_ids) == 0:
            self.skipTest("No PCI devices found.")
        self.allocator = tt_umd.TTDevice.create(
            pci_ids[0]
        ).get_system_memory_allocator()

    def test_write_then_read(self):
        buffer = self.allocator.allocate_buffer(4096)

        buffer.write_to_sysmem(b"\x01\x02\x03\x04", 16)

        self.assertEqual(buffer.get_size(), 4096)
        self.assertEqual(buffer.read_from_sysmem(4, 16), b"\x01\x02\x03\x04")

    def test_memoryview_shares_the_buffer_memory(self):
        buffer = self.allocator.allocate_buffer(4096)

        memoryview(buffer)[0:2] = b"\xab\xcd"

        self.assertEqual(buffer.read_from_sysmem(2), b"\xab\xcd")

    def test_noc_address_only_when_bound(self):
        bound = self.allocator.allocate_buffer(4096, bind_to_noc=True)
        unbound = self.allocator.allocate_buffer(4096)

        self.assertIsNotNone(bound.get_noc_address())
        self.assertIsNone(unbound.get_noc_address())


if __name__ == "__main__":
    unittest.main()
