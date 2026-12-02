# UMD architecture diagrams

Mermaid sources, rendered by GitHub when opened. Each diagram is drawn from the code at the commit in its "Verified against" column. When the code it describes changes, update the diagram and move its commit forward.

| Diagram | Shows | Drawn from | Verified against |
|---|---|---|---|
| [`umd_context.mmd`](umd_context.mmd) | UMD's layers and what they reach in the kernel and on the device | Layer split, KMD interface | `b991f70` |
| [`umd_static_decomposition.mmd`](umd_static_decomposition.mmd) | Components of each layer; solid arrows are required components, dashed arrows optional ones | `TTDeviceModel` and its components, `Cluster`, `Chip` | `b991f70` |
| [`umd_device_lifecycle.mmd`](umd_device_lifecycle.mmd) | Device states, each transition labelled with what triggers it | `TTDevice`, `TopologyDiscovery`, warm reset | `b991f70` |
| [`umd_bringup_sequence.mmd`](umd_bringup_sequence.mmd) | Device bring-up on WH/BH over PCIe | `TopologyDiscovery`, `TTDevice::init_tt_device()` | `b991f70` |
| [`umd_write_sequence.mmd`](umd_write_sequence.mmd) | A control-path write on WH/BH over PCIe, with its failure outcomes | `TTDevice`, `DeviceProtocol` | `b991f70` |
| [`umd_class_hierarchy.mmd`](umd_class_hierarchy.mmd) | Inheritance of `Chip`, `TTDevice`/`TTDeviceModel`, `DeviceProtocol` and topology discovery, with key ownership | Class declarations in `tt-umd` and `tt-umd-workload` | `b991f70` |
| [`umd_topology_discovery.mmd`](umd_topology_discovery.mmd) | Topology discovery: local devices, the ethernet walk, per-architecture decisions and when it stops | `src/topology/` | `b991f70` |
| [`umd_remote_read_sequence.mmd`](umd_remote_read_sequence.mmd) | A read from a remote chip, tunnelled over ethernet through its gateway | `RemoteChip`, `RemoteProtocol`, `RemoteCommunicationLegacyFirmware` | `b991f70` |
| [`umd_simulation_sequence.mmd`](umd_simulation_sequence.mmd) | How UMD starts, reads from and closes the ttsim and RTL simulators, or attaches to a simulator another process hosts | `SimulationChip`, `SimulationTTDevice` and subclasses, `SimulationConnector`, `src/simulation/` | `b991f70` |
| [`umd_warm_reset.mmd`](umd_warm_reset.mmd) | Warm reset: the KMD reset path, the legacy WH/BH paths, the Galaxy UBB IPMI path and listener notifications | `src/warm_reset.cpp`, `src/warm_reset_with_recovery.cpp` | `b991f70` |
