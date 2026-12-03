# Native UET VPP plugins

`uet_native_context_plugin.so` runs the UEC reference transport inside VPP.
The plugin loads the library once and dispatches packets to the VPP worker
that owns the selected execution context.

`uet_native_ofi_channel_plugin.so` exposes per-worker SSVM queues so a
libfabric provider can post operations and read completions.

This review targets the VPP 26.10 SDK. The prototype relies on reference
execution contexts, the buffer loan interfaces, and internal transport
structures. Build the plugin and transport from the same pinned reference tree.

The [public preview](https://github.com/jtollet/uet-vpp-lab/releases/tag/native-preview-v0.1.0)
includes a provider and a two-instance smoke test.
