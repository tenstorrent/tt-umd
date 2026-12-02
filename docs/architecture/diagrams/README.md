# UMD architecture diagrams

Mermaid sources, rendered by GitHub when opened. Each diagram is drawn from the code at the commit in its "Verified against" column. When the code it describes changes, update the diagram and move its commit forward.

| Diagram | Shows | Drawn from | Verified against |
|---|---|---|---|
| [`umd_context.mmd`](umd_context.mmd) | UMD's layers and what they reach in the kernel and on the device | Layer split, KMD interface | `4545bf9` |
| [`umd_static_decomposition.mmd`](umd_static_decomposition.mmd) | Components of each layer; solid arrows are required components, dashed arrows optional ones | `TTDeviceModel` and its components, `Cluster`, `Chip` | `4545bf9` |
| [`umd_device_lifecycle.mmd`](umd_device_lifecycle.mmd) | Device states, each transition labelled with what triggers it | `TTDevice`, `TopologyDiscovery`, warm reset | `4545bf9` |
| [`umd_bringup_sequence.mmd`](umd_bringup_sequence.mmd) | Device bring-up on WH/BH over PCIe | `TopologyDiscovery`, `TTDevice::init_tt_device()` | `4545bf9` |
| [`umd_write_sequence.mmd`](umd_write_sequence.mmd) | A control-path write on WH/BH over PCIe, with its failure outcomes | `TTDevice`, `DeviceProtocol` | `4545bf9` |
