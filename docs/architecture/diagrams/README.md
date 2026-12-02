# UMD architecture diagrams

Mermaid sources, rendered by GitHub when opened. Each diagram is drawn from the code at the commit in its "Verified against" column. When a change touches a path in its "Drawn from" column, update the diagram in the same PR and move its commit forward.

| Diagram | Shows | Drawn from | Verified against |
|---|---|---|---|
| [`umd_context.mmd`](umd_context.mmd) | UMD's layers and what they reach in the kernel and on the device | `tt-umd/CMakeLists.txt`, `tt-umd-workload/CMakeLists.txt`, `tt-umd/src/pcie/` | `b991f70` |
| [`umd_static_decomposition.mmd`](umd_static_decomposition.mmd) | Components of each layer; solid arrows are required components, dashed arrows optional ones | `tt-umd/api/tt-umd/tt_device/`, `tt-umd/api/tt-umd/tt_device_model/`, `tt-umd/src/tt_device_model/`, `tt-umd-workload/src/cluster.cpp` | `b991f70` |
| [`umd_device_lifecycle.mmd`](umd_device_lifecycle.mmd) | Device states, each transition labelled with what triggers it | `tt-umd/src/tt_device/tt_device*.cpp`, `tt-umd/src/topology/`, `tt-umd/src/warm_reset*.cpp`, `tt-umd-workload/src/cluster.cpp` | `b991f70` |
| [`umd_bringup_sequence.mmd`](umd_bringup_sequence.mmd) | Device bring-up on WH/BH over PCIe | `tt-umd/src/topology/`, `tt-umd/src/tt_device/tt_device*.cpp` | `b991f70` |
| [`umd_write_sequence.mmd`](umd_write_sequence.mmd) | A control-path write on WH/BH over PCIe, with its failure outcomes | `tt-umd/src/tt_device/tt_device.cpp`, `tt-umd/src/tt_device/protocol/pcie_protocol.cpp` | `b991f70` |
| [`umd_class_hierarchy.mmd`](umd_class_hierarchy.mmd) | Inheritance of `Chip`, `TTDevice`/`TTDeviceModel`, `DeviceProtocol` and topology discovery, with key ownership | `tt-umd-workload/api/tt-umd-workload/chip/`, `tt-umd/api/tt-umd/tt_device/`, `tt-umd/src/tt_device/protocol/`, `tt-umd/src/tt_device_model/`, `tt-umd/api/tt-umd/topology/`, `tt-umd/src/topology/` | `b991f70` |
| [`umd_topology_discovery.mmd`](umd_topology_discovery.mmd) | Topology discovery: local devices, the ethernet walk, per-architecture decisions and when it stops | `tt-umd/src/topology/` | `b991f70` |
| [`umd_remote_read_sequence.mmd`](umd_remote_read_sequence.mmd) | A read from a remote chip, tunnelled over ethernet through its gateway | `tt-umd-workload/src/chip/remote_chip.cpp`, `tt-umd/src/tt_device/protocol/remote_protocol.cpp`, `tt-umd/src/tt_device/remote_communication*.cpp` | `b991f70` |
| [`umd_simulation_sequence.mmd`](umd_simulation_sequence.mmd) | How UMD starts, reads from and closes the ttsim and RTL simulators, or attaches to a simulator another process hosts | `tt-umd/api/tt-umd/simulation/`, `tt-umd/src/simulation/`, `tt-umd-workload/api/tt-umd-workload/simulation/`, `tt-umd-workload/src/simulation/`, `tt-umd-workload/src/cluster.cpp`, `tt-umd/src/tt_device/*sim*.cpp` | `b991f70` |
| [`umd_warm_reset.mmd`](umd_warm_reset.mmd) | Warm reset: the KMD reset path, the legacy WH/BH paths, the Galaxy UBB IPMI path and listener notifications | `tt-umd/src/warm_reset*.cpp` | `b991f70` |
