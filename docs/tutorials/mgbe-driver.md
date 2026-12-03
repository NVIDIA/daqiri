<!--
SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
SPDX-License-Identifier: Apache-2.0

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
-->

# Tegra MGBE userspace driver

DAQIRI's optional `mgbe` engine exposes the custom Tegra MGBE DMA polling
driver through the normal raw-Ethernet packet API. Its kernel control shim
retains NVIDIA's hardware setup, allocates coherent host buffers and gives one
application exclusive access to up to four RX/TX queue pairs per port. The userspace path polls
descriptors and returns buffers explicitly; it does not use DPDK or AF_XDP.

The initial implementation targets the pinned IGX Thor kernel/driver package
and requires 4-KiB system pages. It supports CPU host buffers with direct or
indirect polling, including mixed modes. Direct TX sends one packet per call;
indirect TX sends bursts through pinned workers. It rejects GPU memory,
offloads, timestamps and reorder. Static hardware flow rules and an automatic
Linux TAP fallback are supported. The ordinary
`ibverbs`/`dpdk` raw defaults remain unchanged.

Build with `-DDAQIRI_ENGINE="mgbe"`, or add `mgbe` to an existing engine list.
Select it explicitly in YAML:

```yaml
daqiri:
  cfg:
    version: 1
    stream_type: raw
    engine: mgbe
    master_core: 0
    memory_regions:
      - {name: RX, kind: host, affinity: 0, num_bufs: 1024, buf_size: 1514}
      - {name: TX, kind: host, affinity: 0, num_bufs: 1024, buf_size: 1514}
    interfaces:
      - name: mgbe
        address: mgbe0_0
        rx:
          queues:
            - {name: RX, id: 0, poll_mode: direct, memory_regions: [RX]}
        tx:
          queues:
            - {name: TX, id: 0, poll_mode: direct, memory_regions: [TX]}
```

Both host regions describe kernel-owned DMA pools. Frame capacities must match
on a port; RX and TX pool counts may differ and range from 64 through 1048576.
Counts need not be powers of two. Descriptor rings use the largest power of two
at most 4096 fitting every pool on the port. `buf_size` is the maximum L2 frame
excluding FCS; the IP MTU is fourteen bytes smaller. External memory bindings
are unsupported.

For indirect operation, set `poll_mode: indirect`, `cpu_core` and `batch_size`
(1..64) on each indirect queue. On RX, `timeout_us` publishes a partial batch
after the first packet has waited that long; zero waits for a full batch.
For example, replace the queue entries above with:

```yaml
rx:
  queues:
    - {name: RX, id: 0, poll_mode: indirect, cpu_core: 8, batch_size: 32,
       timeout_us: 100, memory_regions: [RX]}
tx:
  queues:
    - {name: TX, id: 0, poll_mode: indirect, cpu_core: 8, batch_size: 32,
       memory_regions: [TX]}
```

Choose worker CPUs available on your host and run application work on separate
cores. RX and TX on the same core share one poller; different cores use separate
pollers. Indirect mode passes mapped DMA buffer ownership between worker and
application without copying packet payloads. A successful send transfers burst
ownership to the engine, and TX buffers are reused only after completion.
Application threads may own different bursts concurrently; each burst must have
one owner at a time. Stop application threads before shutdown.

Both modes support **up to four hardware RX/TX queue pairs per interface**,
with IDs `0..N-1` and matching RX/TX queue sets. One application may own up to
four interfaces. Each queue direction uses a distinct host memory region;
all regions on one port must have equal frame capacities. `num_bufs` is the
independent packet-pool capacity (64..1048576), including non-power-of-two
counts. Descriptor rings use the largest power of two up to 4096 fitting all
port pools. RX replaces held buffers from its free pool; TX buffers remain
unavailable until completion. Large pools use DMA chunks of at most 2 MiB.
Without explicit flow rules, hardware RSS distributes IPv4 UDP/TCP flows across the enabled RX queues;
unhashed traffic uses queue zero. A single flow stays on one queue.

Run the existing raw TX/RX application with these configs; no MGBE-specific
application is required. Set `bench_tx.eth_src_addr` to the MGBE port MAC and
`bench_tx.eth_dst_addr` to the cabled peer MAC, then choose available `bench_rx.cpu_core` / `bench_tx.cpu_core` values. These sections
are included in every MGBE sample, with TX batches matching the queue mode.

```bash
sudo build/mgbe/examples/daqiri_bench_raw_gpudirect \
  examples/mgbe/daqiri_mgbe_indirect.yaml --seconds 10 --workload none
```

RX counts incoming frames while TX independently generates UDP traffic. Run a
compatible sender/receiver on the peer. The driver uses CPU host memory; leave
GPU workloads disabled. The latency preset selects small rings for direct
polling; use perftest to measure latency.

The complete indirect sample is `examples/mgbe/daqiri_mgbe_indirect.yaml`;
`examples/mgbe/daqiri_mgbe_4q.yaml` enables four queue pairs. Workers sharing
a `cpu_core` are grouped across queues and ports. Poll RX by DAQIRI port ID
(configuration order) and queue ID; set both in the TX burst header before
reserving buffers. RX metadata retains the port/queue identity. RX metadata
pools are sized per queue; TX metadata is shared across the engine.

The module and userspace driver must both use **control ABI v4**. Flow matching
uses the existing public DAQIRI ABI v3 types. Rebuild and reload the matching
shim after upgrading. The module manager's `--interface`
accepts a comma-separated list of MGBE netdevs or `all` for multi-port sessions.

Before runtime, load the matching shim in exclusive-port mode and quiesce the
kernel netdev. Replacing `nvethernet` affects all its MGBE ports; the supplied
loader checks ownership and preserves a stock rollback path. Applications
must release outstanding bursts before shutdown. Link loss invalidates the
session and requires reopening it.

The experimental driver has an unresolved intermittent first-frame RX visibility
issue observed on isolated cores. Simultaneous four-interface MAC-loopback
stress also observed an early packet loss with a MAC CRC counter increment;
that stress matrix did not complete without errors. Multi-port operation remains
experimental. Validate cold startup as well as sustained traffic for the deployment.

See the [driver source and complete build/install/rollback instructions](https://github.com/NVIDIA/daqiri/tree/main/drivers/mgbe)
for the pinned vendor source, headers, container commands, installed artifacts
and cabled TX/RX smoke test. The source-tree instructions live at
`drivers/mgbe/README.md` and the complete sample is
`examples/mgbe/daqiri_mgbe.yaml`.

## Hand unhandled frames to Linux

For automatic fallback, set `rx.flow_isolation: true` and add `rx.flows` with
single-queue actions. The library programs the MGBE hardware parser, reserves
one private RX/TX queue pair and creates `<netdev>-tap`. Frames missing every
rule go to Linux; Linux replies use the private TX queue without application
TAP calls. Assign Linux IP addresses/routes to the TAP while DAQIRI runs.
The physical port remains exclusively owned by DAQIRI.

At most **three application queue pairs** may be configured with isolation;
four fail validation before acquiring hardware. Application IDs stay unchanged.
Workers forwarding TAP traffic use `master_core` with `SCHED_OTHER`; choose a
housekeeping CPU. Queues are bounded, and `print_stats()` reports fallback
traffic and drops. No rules plus isolation sends all traffic to TAP. Rules
without isolation send misses to application queue zero.

Hardware rules use the same Ethernet MAC, IPv4/UDP, UDP flex-item and eCPRI
flow fields as the ConnectX engines. Address/length-only IPv4 criteria leave
the IP protocol wildcard; UDP port/flex criteria select UDP. IPv6,
TCP-specific and VLAN-specific matches are unsupported.
Rules are ordered, disable RSS, and consume a finite parser table;
unsupported actions and table exhaustion fail initialization. See the
configuration reference and source-tree driver guide for parser limits.
Start with `examples/mgbe/daqiri_mgbe_isolated.yaml`.

The manual integration test in `drivers/mgbe/tests/tap_echo_test.cpp` shows the
following application-controlled helper, and remains available when automatic
isolation is disabled.

The optional TAP helper lets Linux handle ARP, ICMP and socket traffic while
DAQIRI owns the physical port. Build the library and `daqiri_mgbe_tap_echo_test` target with `BUILD_TESTING=ON`, then run:

```bash
sudo taskset -c 10 build/mgbe/tests/cpp/daqiri_mgbe_tap_echo_test \
  examples/mgbe/daqiri_mgbe_latency.yaml \
  --tap mgbe-kernel0 --tap-cpu 2 --udp-port 9000
```

Choose application/worker CPUs available on your machine. While the process
runs, assign the Linux address to its TAP rather than to the physical netdev:

```bash
sudo ip address add 198.18.77.1/30 dev mgbe-kernel0
```

The example echoes IPv4/UDP destination port 9000 and copies other received
frames into a bounded kernel handoff. Kernel replies return through DAQIRI TX
queue zero on its application owner; the TAP worker performs kernel I/O on CPU
2 under normal scheduling. This example supports one physical interface with
multiple queue pairs. The helper is opt-in and requires `/dev/net/tun` and
`CAP_NET_ADMIN`. Closing its nonpersistent FD removes the TAP and its routes.
Queue exhaustion is reported as drops; applications should monitor it and
measure latency under the intended kernel-traffic load. See the
[C++ helper contract](../api-reference/cpp.md#tegra-mgbe-raw-ethernet).


## DAQIRI perftest

The unified [perftest launcher](../benchmarks/perftest.md#mgbe-and-connectx-peers)
accepts `--transport raw --engine mgbe`. It supports direct and indirect polling,
bandwidth and software latency, and a timestamp-free MGBE echo responder for a
ConnectX hardware-RTT initiator. Generated configurations include the paired
native queues required by MGBE even for one-way bandwidth traffic. Start from
`--dry-run` before loading traffic. MGBE has exclusive ownership of the physical
interface; use a separate management interface for the TCP control channel.
