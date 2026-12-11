// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <nanobind/nanobind.h>
#include <nanobind/stl/optional.h>
#include <nanobind/stl/unique_ptr.h>

#include <cstddef>

#include "tt-umd/system_memory/sysmem_buffer.hpp"
#include "tt-umd/system_memory/system_memory_allocator.hpp"

namespace nb = nanobind;
using release_gil = nb::call_guard<nb::gil_scoped_release>;

using namespace tt::umd;

namespace {

// Python's buffer protocol: memoryview(buffer) reads and writes the buffer's memory in place, and keeps the
// buffer alive.
int system_memory_buffer_getbuffer(PyObject *exporter, Py_buffer *view, int flags) {
    SysmemBuffer *self = nb::inst_ptr<SysmemBuffer>(exporter);
    return PyBuffer_FillInfo(view, exporter, self->get_va(), static_cast<Py_ssize_t>(self->get_size()), 0, flags);
}

PyType_Slot system_memory_buffer_slots[] = {
    {Py_bf_getbuffer, reinterpret_cast<void *>(system_memory_buffer_getbuffer)}, {0, nullptr}};

}  // namespace

void bind_system_memory(nb::module_ &m) {
    nb::class_<SysmemBuffer>(
        m,
        "SystemMemoryBuffer",
        nb::type_slots(system_memory_buffer_slots),
        "Host memory that the device can reach, released when the object is destroyed. Created by "
        "SystemMemoryAllocator.allocate_buffer(). memoryview(buffer) gives its memory without a copy.")
        .def("get_size", &SysmemBuffer::get_size, "Size of the buffer in bytes.")
        .def(
            "get_noc_address",
            &SysmemBuffer::get_noc_address,
            "Address on the PCIe tile at which every tile reaches the start of the buffer over the NOC, or None if "
            "the buffer is not bound to the NOC.")
        .def(
            "write_to_sysmem",
            [](SysmemBuffer &self, nb::bytes data, size_t offset) {
                const char *source = data.c_str();
                const size_t size = data.size();
                nb::gil_scoped_release release;
                self.write_to_sysmem(source, size, offset);
            },
            nb::arg("data"),
            nb::arg("offset") = 0,
            "Copies data into the buffer at offset. The device is not involved.")
        .def(
            "read_from_sysmem",
            [](SysmemBuffer &self, size_t size, size_t offset) {
                // Filled in place, so the bytes are copied once.
                nb::bytearray data;
                data.resize(size);
                void *destination = data.data();
                {
                    nb::gil_scoped_release release;
                    self.read_from_sysmem(destination, size, offset);
                }
                return data;
            },
            nb::arg("size"),
            nb::arg("offset") = 0,
            "Returns a copy of size bytes of the buffer at offset. The device is not involved.");

    nb::class_<SystemMemoryAllocator>(
        m, "SystemMemoryAllocator", "Creates host memory buffers that a device can reach. Owned by its TTDevice.")
        .def(
            "allocate_buffer",
            &SystemMemoryAllocator::allocate_buffer,
            nb::arg("size"),
            nb::arg("bind_to_noc") = false,
            // A buffer must not outlive the allocator that pinned it.
            nb::keep_alive<0, 1>(),
            release_gil(),
            "Allocates host memory, pins it and maps it for the device. With bind_to_noc every tile can reach it "
            "over the NOC, at SystemMemoryBuffer.get_noc_address() on the PCIe tile; otherwise only the PCIe tile "
            "can.");
}
