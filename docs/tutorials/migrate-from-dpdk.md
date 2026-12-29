---
hide:
  - navigation
---

# Migrate from DPDK to ibverbs

DAQIRI has removed the DPDK engine. The raw Ethernet stream remains available
through ibverbs on supported mlx5 NICs.

## Update the build and configuration

1. Build the RDMA container with ibverbs. For a bare-metal build, set
   `-DDAQIRI_ENGINE=ibverbs` when configuring CMake.

   ```bash
   BASE_TARGET=rdma DAQIRI_ENGINE=ibverbs scripts/build-container.sh
   ```

2. Keep `stream_type: "raw"` in your YAML and replace `engine: "dpdk"` with
   `engine: "ibverbs"`. Set each interface `address` to the PCI BDF of an
   Ethernet port exposed by the mlx5 RDMA driver. Verify that `ibv_devinfo`
   sees the device. [System configuration](system_configuration.md).

3. If you explicitly select NICs for the cabled benchmark, rename
   `DPDK_TX_PCI` and `DPDK_RX_PCI` to `RAW_TX_PCI` and `RAW_RX_PCI`. When
   using the raw benchmark with a prebuilt packet header, set
   `bench_tx.eth_src_addr` to the TX port's MAC.
   [Raw Ethernet benchmarking](../benchmarks/raw_benchmarking.md).

4. Run `daqiri_config_validate your-config.yaml`, then run a raw Ethernet
   smoke test with the target NIC. Configuration validation checks YAML and
   hardware-independent rules. The smoke test verifies that the NIC can
   program and exercise the configured flows.
   [Flow programming smoke test](../benchmarks/raw_benchmarking.md#flow-programming-smoke-test).

## Review application behavior before switching

### RX segments share a packet lifetime

In raw ibverbs, freeing RX segment 0 releases the entire packet for reuse,
including the GPU payload in a header-data split (HDS) configuration. Freeing
a higher segment index alone leaves the packet allocated. If the NIC reuses a
released buffer while a CUDA kernel is still reading it, the kernel can see
overwritten data.

Keep the RX burst until all CPU and GPU consumers are finished. For asynchronous
CUDA work, wait for completion in every consuming stream before calling
`free_all_packets_and_burst_rx()`. If you release individual packets, call
`free_packet()` once per packet after all its segments are done.
[C++ buffer ownership](../api-reference/cpp.md#rx-step-3-free-buffers).

### Queue flushing and TX flow matching

- **Queue flushing.** The C++ and Python `flush_port_queue()` calls log an
  unsupported-operation error on ibverbs and return without draining the
  queue. To discard bursts already available to the application, dequeue and
  free them. An empty poll can leave packets pending in hardware or in a
  partial burst. Use a packet-level session marker, such as an epoch, if
  processing must exclude traffic from a previous session.
  [RX polling and receive-session boundaries](../api-reference/cpp.md#pausing-and-resuming-rx-workers).
- **TX IPv4 length matching.** An `ipv4_len` match in `tx.flows` causes
  ibverbs initialization to fail with `GENERIC_FAILURE`. If the length
  determines which packets get transformed, use a supported match that
  selects the same packets or perform the selection and transformation in
  the application. The field remains available for supported RX rules.
  [Transmit flow configuration](../api-reference/configuration.md#transmit-flows).

### Observability and hardware-free tests

- **OpenTelemetry.** Raw ibverbs does not export the DPDK per-port and
  per-queue OpenTelemetry counters. Use `print_stats()` for DAQIRI queue
  diagnostics and `mlnx_perf` for NIC throughput counters. Socket and RoCE
  instrumentation remains available in metrics-enabled builds.
  [OpenTelemetry metrics](../api-reference/cpp.md#opentelemetry-metrics).
- **GPU reorder profiling.** Remove `DAQIRI_REORDER_GPU_PROFILE` from build
  scripts. The DPDK reorder CUDA-event instrumentation was removed.
- **Software loopback.** Raw Ethernet has no hardware-free loopback. Use
  `loopback: "hw"` for single-port raw loopback when the mlx5 NIC remains
  enumerated without a cable. Use a cabled raw smoke test on systems that
  remove the NIC when unplugged. For hardware-free testing, use the
  configuration validator or the Linux UDP loopback benchmark. The UDP
  benchmark exercises the socket path.
  [Single-port hardware loopback](../benchmarks/raw_benchmarking.md#single-port-hardware-loopback-without-a-cable) ·
  [Socket and RDMA benchmarks](../benchmarks/socket_benchmarking.md).
