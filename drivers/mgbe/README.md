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

This experimental driver gives DAQIRI exclusive ownership of selected Tegra MGBE
ports. NVIDIA's `nvethernet` kernel driver retains clock, reset, PHY, MAC and
IOMMU setup. An opt-in control shim allocates coherent host-memory DMA pools
and maps descriptor rings, packet buffers and DMA doorbells into userspace.
The userspace driver polls those rings with ARM DMA/MMIO barriers; data
interrupts and the kernel packet path are disabled for the acquired port.

The DAQIRI adapter is selected with `stream_type: raw` and `engine: mgbe`.
It is independent of DPDK, libibverbs and AF_XDP. Other raw-engine defaults
remain unchanged; select MGBE explicitly.

## Supported configuration

- Linux on IGX Thor/Tegra264 with **4-KiB system pages**, matching kernel/OOT
  headers and the pinned Canonical `tegra-oot` source below. The first source
  port targets IGX 2.0's `nvethernet` source fingerprint
  `ACEB0B6366A461508EE22A8` and Linux
  `6.8.0-202601282310-nvidia-tegra-ppadev-rt`. Other releases require a matching
  source port and renewed DMA/lifecycle validation; the builder rejects them.
- One through four exclusive interfaces, with one through four RX/TX queue
  pairs on each. Queue IDs must be unique and contiguous from zero in both
  directions. `address` is the Linux netdev name (`mgbe0_0` through `mgbe3_0`),
  not a PCI address. The kernel advertises the ordinary DT DMA channels it can
  expose and rejects larger requests; camera/VM channels are excluded.
- Each direction supports `poll_mode: direct` or `poll_mode: indirect`, including
  mixed modes. One application thread owns each direct queue direction; separate
  queues and directions may use separate threads. Pin application threads to
  their intended CPUs. Direct queues omit `cpu_core`, `batch_size`
  and `timeout_us` and create no worker for that direction.
- Indirect queues require `cpu_core` and `batch_size` (1..64). Pinned pollers
  service DMA, with bounded preallocated handoff rings between pollers and
  application threads. All indirect queues assigned to the same core share one
  worker, including queues on different interfaces; different cores use
  separate workers. Each queue has its own polling budget and bounded backlog. Applications may pass distinct bursts between threads;
  each burst must have only one application owner at a time. Shutdown requires
  application threads to stop using the engine first.
- Two distinct `kind: host`, DAQIRI-owned memory regions per queue pair: one
  per direction, never shared between queues or ports. All regions on a port
  must have equal `buf_size`; pool counts may differ by queue and direction. Pools are allocated by the kernel shim,
  rather than by the generic userspace host allocator. External bindings,
  GPU/host-pinned/huge memory and physical header/data splits are rejected.
- `num_bufs` sizes each packet pool independently, from 64 through 1048576;
  pool counts need not be powers of two. Descriptor rings use the largest
  power of two at most 4096 that fits every pool on the port. Existing 64-buffer
  configurations retain their 64-entry rings. For example, RX `num_bufs: 65536`
  and TX `num_bufs: 51200` use 4096-entry descriptor rings.
  Large pools are mapped into contiguous userspace addresses from independent
  DMA allocations of at most 2 MiB. Allocation failure aborts initialization.
  RX replaces application-held buffers with free pool buffers while capacity
  remains. With no spare buffers, RX waits for releases; unrecycled packets can
  exhaust the pool and cause NIC drops. TX recycles slots only after completion.
  `buf_size` is the maximum L2 frame excluding FCS, from 82 through 9014 bytes;
  the configured IP MTU is `buf_size - 14`. The sample uses standard MTU 1500.
- Direct TX reserves one packet at a time; direct RX returns up to 64 packets.
  Indirect TX accepts 1..`batch_size` packets per submission, supports multiple
  unsubmitted reservations and batches DMA doorbells. Indirect RX publishes
  full batches, or partial batches after `timeout_us` from their first packet;
  zero disables the timeout and waits for a full batch.
- RX data is read directly from mapped DMA buffers in both modes. TX writes
  directly into mapped TX slots, with no worker payload copy. RX buffers remain
  application-owned until freed. Successful TX submission transfers burst
  ownership to the engine; failed submission leaves ownership with the caller.
  Hardware-owned TX slots are recycled only after completion. Metadata and
  payload exhaustion return the usual no-free-buffer statuses. Unreleased RX
  packets can exhaust the spare pool and block ring rearming; an exhausted RX
  handoff leaves packets on the bounded hardware ring, which can eventually drop new arrivals.
- No reorder, pacing, accurate send, hardware timestamps, offloads or
  internal-loopback mode through this engine. Without explicit flow rules,
  IPv4 UDP/TCP flows are distributed across the enabled RX queues by hardware
  RSS, with a per-port key and a balanced 128-entry table. Packets without an
  applicable hash enter queue zero. One flow stays on one queue; several flows
  are needed to spread receive work over cores. Hardware matching and automatic
  Linux fallback are described below.
  Unsupported configuration fails the native validator before hardware opens.

Raw Ethernet frames are exposed directly. Leave the physical Linux netdev
unaddressed; the optional TAP below can carry Linux addresses.
The Ethernet/IPv4/UDP header helpers fill the source MAC, calculate the IPv4
checksum in software and use a legal zero UDP checksum. Applications may also
construct complete raw frames themselves. Hardware timestamps and optional
runtime flow/resource operations return `NOT_SUPPORTED`.

## Direct polling and a small latency working set

[`examples/mgbe/daqiri_mgbe_latency.yaml`](../../examples/mgbe/daqiri_mgbe_latency.yaml) uses 64-entry
RX/TX rings and DMA pools for a direct, one-outstanding-packet application.
This reduces the active cyclic buffer working set; it also limits buffering
against bursts or application stalls. Keep larger rings for throughput workloads
and increase packet-pool counts for throughput workloads. Buffer frame capacities
must match on each port; pool counts can differ. This preset does not
change the ordinary or indirect examples. Pin the application to an available
isolated CPU before polling; the engine does not select an application CPU.

Empty direct RX polls leave free burst metadata untouched. The engine validates
burst addresses against its preallocated metadata array before accessing them;
state and direct-thread ownership checks still apply. Bursts remain invalid
after submission, release or shutdown.

Direct TX reserves an available slot without scanning completions first. When
one thread owns both directions, empty RX polls service TX completions outside
the response submission path. Separate RX/TX owners never service each other's
queues. TX-only and continuously busy applications reclaim when the TX ring
needs credits; `wait_for_tx_idle()` explicitly drains completions at shutdown.
No hardware-owned TX slot is reused before its ordered completion and DMA read
barrier. The indirect worker retains its normal completion and batching loop.

## Hardware matching and automatic Linux fallback

Static `rx.flows` rules are compiled into the MGBE Flexible Receive Parser
(FRP). They run in configuration order; the first match selects its single
`action: {type: queue, id: N}` destination. Matching does not require an
application poller to inspect packets on other queues. Supported criteria:

- Exact Ethernet source/destination MAC addresses (`match.ethernet`), alone
  or combined with the following criteria.
- Existing IPv4/UDP fields (`udp_src`, `udp_dst`, `ipv4_src`, `ipv4_dst`,
  `ipv4_len`). Zero ports/legacy IPv4 addresses retain their wildcard meaning.
- Existing UDP flex items: one masked 32-bit comparison at an offset after
  the UDP header, including comparisons crossing word boundaries.
- Existing eCPRI EtherType, message type and identifier criteria.

These are the existing DAQIRI flow fields also used by the ConnectX engines;
MGBE adds no match syntax or public flow types. Address/length-only rules
select untagged IPv4 and leave the IP protocol wildcard, as on ConnectX.
UDP ports or flex activation additionally select UDP. IPv4 port matching
handles all legal IHL values and excludes noninitial fragments. IPv6,
TCP-specific and VLAN-specific matches are unsupported.

Hardware rule mode disables RSS. A rule selects one queue; grouped RSS
destinations, transforms, arbitrary protocol parsers and runtime flow changes
remain unsupported. Rules consume aligned 32-bit parser instructions, including
guard comparisons and the final catch-all. IPv4 port/flex rules expand over
eleven IHL values. Hardware limits are queried and checked before DMA starts;
an unsupported rule or exhausted table fails initialization rather than
installing a weaker match. `get_packet_flow_id()` returns the first matching
rule ID, derived in software from the hardware-routed frame.

Set `rx.flow_isolation: true` to create **`<netdev>-tap`**, such as
`mgbe0_0-tap`. The library reserves one private RX/TX hardware queue pair and
programs the catch-all to that queue. Its own forwarding worker copies misses
to TAP and transmits Linux replies; applications need no TAP calls and need
not poll for fallback traffic. The TAP I/O and forwarding workers run on
`master_core` under `SCHED_OTHER`; choose a housekeeping CPU. The fallback uses
bounded queues and may drop under overload; `print_stats()` reports delivered,
dropped, invalid and error counters. A failed TAP worker faults the session.

Isolation permits **at most three application queue pairs per interface** on
this four-pair implementation. Defining four with isolation produces a clear
validation error before opening the NIC. Application queue IDs remain `0..N-1`;
the private pair is not exposed through the DAQIRI packet API. Isolation with
no rules sends all traffic to TAP. Without isolation, unmatched traffic enters
application queue zero and no TAP/private pair is created.

With isolation, physical DMA channel zero is the private pair, including frames
the parser bypasses because they are shorter than an inspected field. Logical
application queue `N` maps to DMA channel `N+1`; this does not change DAQIRI
queue IDs or require polling another application queue for Linux traffic.

[`examples/mgbe/daqiri_mgbe_isolated.yaml`](../../examples/mgbe/daqiri_mgbe_isolated.yaml) selects
UDP destination port 9000 for application queue zero and hands everything else
to Linux:

```bash
sudo build/mgbe/examples/daqiri_bench_raw_gpudirect \
  examples/mgbe/daqiri_mgbe_isolated.yaml --seconds 30 --workload none
# While it runs; assign an unused subnet appropriate for your cabled peer:
sudo ip address add 198.18.77.1/30 dev mgbe0_0-tap
```

Ordinary Linux applications bind addresses on the TAP. The physical interface
stays exclusive and unaddressed. Closing the engine removes TAP and its routes.
Do not use the manual TAP test's `--tap` option together with automatic
isolation. TAP creation requires `CAP_NET_ADMIN` and `/dev/net/tun`.

Rebuild **both** the shim and DAQIRI: this feature uses control **ABI v4** and
the existing public **DAQIRI ABI v3**. Consumers built against the temporary
ABI v4 flow extension must be rebuilt against the restored ABI v3 library.

## Optional application-controlled Linux exception path

`mgbe::KernelTap` provides a bidirectional TAP interface for Ethernet frames an
application chooses to hand to Linux. The PMD retains exclusive ownership of
the physical port; Linux addresses and routes belong to the virtual TAP.
Use this helper when automatic `flow_isolation` is disabled. Creating the TAP
requires `CAP_NET_ADMIN` and `/dev/net/tun`.

`send_to_kernel()` copies a frame into a bounded preallocated handoff queue,
so the caller can immediately release its DMA RX buffer. It returns false on
queue exhaustion rather than blocking a poller. A worker pinned to
`worker_cpu` performs TAP reads/writes under `SCHED_OTHER`, even when its creator
uses a real-time policy. Producers make no wakeup syscall; the worker uses a
1-ms polling timeout to check their queue. This adds latency to
the kernel exception path. Measure the fast path's tail latency under the
expected exception load.

Call `mgbe::transmit_from_kernel()` on the normal DAQIRI TX queue owner, after
latency-sensitive work. It submits at most one kernel-return frame per call,
using the ordinary DAQIRI API. The worker never accesses NIC DMA queues. The
handoffs permit multiple producers/consumers; each NIC TX queue still has one
owner. Keep the TAP MTU within the configured DAQIRI frame capacity. TAP
checksum/GSO offloads are disabled, and short kernel frames are zero-padded to
the minimum Ethernet size.

The manual TAP test (`drivers/mgbe/tests/tap_echo_test.cpp`) enables this explicitly:

```bash
# After acquiring the port as described below; select available CPUs.
sudo taskset -c 10 build/mgbe/tests/cpp/daqiri_mgbe_tap_echo_test \
  examples/mgbe/daqiri_mgbe_latency.yaml \
  --tap mgbe-kernel0 --tap-cpu 2 --udp-port 9000

# In another terminal, while the test runs:
sudo ip address add 198.18.77.1/30 dev mgbe-kernel0
```

With TAP enabled, the test echoes unfragmented IPv4/UDP frames for the
selected destination port (default 9000) and forwards other received frames,
including ARP and ICMP, to Linux. It supports one physical interface with
multiple queue pairs; kernel-return TX uses queue zero. Its ordinary echo
behavior is retained when TAP is omitted. Give the cabled peer a compatible IP
address to use ordinary Linux sockets or ping the TAP address.

The TAP requires a new name; existing interfaces are refused. It is
nonpersistent: closing its FD removes the interface and its addresses/routes.
Quiesce application producers/consumers before `stop()`. Shutdown stops the
worker and reports discarded queued frames; worker faults surface as
exceptions. Monitor these counters and apply an explicit policy for drops.
For multiple ports, create a helper per physical port with its MAC and MTU.

Custom DAQIRI applications include `mgbe_tap_daqiri.hpp`, add the driver include
directory, and link the MGBE engine library alongside DAQIRI (installed CMake
targets `daqiri::mgbe` and `daqiri::daqiri`). Headers are packaged under
`share/daqiri/drivers/mgbe/include`. The standalone driver CMake project also
builds the helper in `daqiri_mgbe_driver` without a DAQIRI dependency; use
`has_tx()`/`receive_from_kernel()` with that driver's TX API.

## Selecting indirect mode

[`examples/mgbe/daqiri_mgbe_indirect.yaml`](../../examples/mgbe/daqiri_mgbe_indirect.yaml) uses one
worker on CPU 8 for both directions, batches of 32 and a 100-us partial RX
batch timeout. Choose an available CPU for your host and pin application work
on a separate core. Set different RX/TX `cpu_core` values for separate pollers.
A failed worker affinity request aborts initialization and releases the port.
Workers inherit the creating thread's scheduling policy; the engine sets their
CPU affinity. Isolate worker CPUs through host configuration if required.

```yaml
rx:
  queues:
    - name: RX
      id: 0
      poll_mode: indirect
      cpu_core: 8
      batch_size: 32
      timeout_us: 100
      memory_regions: [RX]
tx:
  queues:
    - name: TX
      id: 0
      poll_mode: indirect
      cpu_core: 8
      batch_size: 32
      memory_regions: [TX]
```

Use the normal DAQIRI burst API. Set the TX header's packet count to the desired
burst size before `get_tx_packet_burst()`, then fill and set lengths for every
packet before `send_tx_burst()`. `wait_for_tx_idle()` drains queued and posted
sends; it returns `RESOURCE_IN_USE` while the application holds unsubmitted TX
buffers. Link/session faults fail operations and require shutdown/restart.

## Multiple queues and interfaces

[`examples/mgbe/daqiri_mgbe_4q.yaml`](../../examples/mgbe/daqiri_mgbe_4q.yaml) enables RX/TX queue
pairs 0..3 on `mgbe0_0`, with workers on CPUs 8..11. Add interface blocks for
other MGBE ports, using distinct memory regions for every queue direction.
Interfaces receive DAQIRI port IDs in configuration order. Set the desired
port and queue in the TX burst header before reserving packet buffers, and
poll RX using that same `(port_id, queue_id)` API addressing. RX metadata
identifies the actual interface and queue. A burst bound to one queue cannot
be submitted on another by changing its header.

`rx_meta_buffers` sizes each RX queue's metadata pool; TX metadata is a shared
pool of `tx_meta_buffers` leases, assigned to a queue when packets are reserved.
Hardware rings, packet slots, RX handoffs, TX pending lists and completion
recycling are independent per queue. Held RX buffers or TX exhaustion on one
queue do not consume another queue's DMA slots. `wait_for_tx_idle()` drains all
queues; stop new submissions first. A link or DMA fault stops every DMA channel
on that port and invalidates the DAQIRI session, which requires shutdown/restart.

The control shim and userspace driver must both use **control ABI v4**. Rebuild
and reload the matching module and rebuild applications using the low-level
C++ driver. Older ABI configure requests are rejected before DMA allocation. The
low-level `Device` accepts a queue count and exposes `queue(id)`; RSS key/table
queries and updates are available before start in RSS mode. Explicit hardware
flow programming is mutually exclusive with RSS; use the ordered FRP rules
and queried limits described above.

To expose multiple ports, pass a comma-separated netdev list or `all` to the
module manager's `--interface` option. Acquisition remains exclusive per port,
and the existing guards still refuse module replacement while any MGBE port is
live/configured or a dependency is active. For example, after quiescing ports:

```bash
drivers/mgbe/container.sh --root python3 drivers/mgbe/manage_module.py load \
  --module "$PWD/build/mgbe-kernel-v4/nvethernet/nvethernet.ko" \
  --interface all --state "$PWD/build/mgbe-module.json" --unload-idle-coe
```

Multiple queues share their port's physical bandwidth. Throughput gains depend
on frame size, batching, flow distribution and CPU placement and must be measured
on the target system.

## Build and install DAQIRI

Use the repository's project container as described in the main build guide.
CUDA remains a DAQIRI build dependency even though this engine uses CPU memory.
Build as the normal user; root access is needed only for module management and
hardware runtime. The optional container wrapper supplies the project's normal
privileged NVIDIA build environment and exposes all GPUs.

```bash
# Build daqiri:local first using scripts/build-container.sh if needed.
docker build --network host -f drivers/mgbe/Dockerfile -t daqiri:mgbe .
drivers/mgbe/container.sh cmake -S . -B build/mgbe \
  -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=ON \
  -DDAQIRI_ENGINE="mgbe" -DDAQIRI_BUILD_PYTHON=OFF -DDAQIRI_ABI_VERSION=3
drivers/mgbe/container.sh cmake --build build/mgbe -j8
drivers/mgbe/container.sh ctest --test-dir build/mgbe --output-on-failure

# Installation does not replace or load a kernel module.
sudo cmake --install build/mgbe --prefix /opt/daqiri
```

To retain ConnectX engines as well, use `-DDAQIRI_ENGINE="dpdk ibverbs mgbe"`.
The default build remains `dpdk ibverbs`. Python builds expose
`daqiri.EngineType.MGBE` and use the same YAML and packet API. CMake consumers
link `daqiri::daqiri`; the optional engine is installed as `libdaqiri_mgbe`.
Driver sources and management scripts are installed below `share/daqiri/drivers/mgbe`.
Example configurations live in `examples/mgbe` and install below
`share/daqiri/examples/mgbe`.
The explicit ABI setting also updates CMake caches from the temporary ABI v4
flow extension; consumers of that extension must be rebuilt.
For a non-system prefix, add its `lib` directory to `LD_LIBRARY_PATH`; Python
also needs its `lib/python` directory on `PYTHONPATH`.

The hardware-free tests include parser-program bounds, masked comparisons,
field layouts, queue-capacity rejection before acquisition, flow IDs,
bidirectional automatic TAP forwarding in direct/indirect mode, and cleanup
after parser/TAP initialization failure. For an explicitly acquired test port,
the separate hardware test checks matching and fallback queues with internal
MAC loopback, packet contents and repeated ring reuse:

```bash
# Requires a loaded matching shim and an idle, exclusive test port.
# This is a correctness test; it does not measure wire latency or bandwidth.
drivers/mgbe/container.sh --root \
  build/mgbe/tests/cpp/daqiri_mgbe_flow_hardware_test /dev/mgbe-pmd-mgbe0_0
```

It is never registered with CTest. Follow with cabled testing of application
traffic alongside ping and TCP/UDP sockets bound to the automatic TAP. Keep
startup/loopback failures in the validation record; the experimental startup
limitations described above remain relevant.

## Build and install the kernel control shim

The shim patches a **copy** of the pinned NVIDIA/Canonical driver; it does not
modify the checked-out vendor source or `/lib/modules`. Preserve the GPL and
MIT notices in [NOTICE](NOTICE). The generated `vendor.patch` includes the
complete kernel integration and UAPI.

```bash
git clone --depth 1 --branch v2.4.0-1_igx-2.0 \
  https://git.launchpad.net/~ubuntu-tegra/+git/tegra-oot /tmp/tegra-oot
git -C /tmp/tegra-oot rev-parse HEAD
# Must be 85b5dd4a7b14c7311c651b4fd9e60515a813da0f.

# Install the running kernel's headers and IGX OOT headers first. The builder
# uses /lib/modules/$(uname -r)/build and the matching OOT Module.symvers.
drivers/mgbe/container.sh bash drivers/mgbe/build-kernel.sh \
  /tmp/tegra-oot build/mgbe-kernel-v4 patched

sudo install -d /opt/daqiri/lib/modules/"$(uname -r)"
sudo install -m 0644 build/mgbe-kernel-v4/nvethernet/nvethernet.ko \
  /opt/daqiri/lib/modules/"$(uname -r)"/nvethernet.ko
```

Use a new kernel build directory each time. The package stays outside the
kernel module search path, so `modprobe nvethernet` remains the stock rollback
path. No `depmod`, boot-time module replacement, device-tree change or firmware
flash is required. The board's configured link speed is unchanged by this driver.

## Acquire, run and restore

Module replacement temporarily removes **all four MGBE netdevs**. Use a
separate management interface. Record the original address/UP/MTU settings and
NetworkManager state before quiescing the data ports:

```bash
drivers/mgbe/container.sh --root python3 drivers/mgbe/manage_module.py inspect \
  > build/mgbe-before.json
```

Stop traffic and network management on these dedicated data ports, remove their
addresses, and bring them down before loading. The loader refuses every live
or configured MGBE port. It also refuses active camera/CoE users; the optional
flag below removes only verified idle `tegra_capture_coe`. The module journal
records the state **at load time**, after preparation, so restore any earlier
network-manager and UP/address changes from the pre-quiesce record yourself.

```bash
drivers/mgbe/container.sh --root python3 drivers/mgbe/manage_module.py load \
  --module /opt/daqiri/lib/modules/"$(uname -r)"/nvethernet.ko \
  --interface mgbe0_0 --state "$PWD/build/mgbe-module.json" --unload-idle-coe
```

If using the container, bind-mount `/opt/daqiri` to load the installed artifact,
or use `--module "$PWD/build/mgbe-kernel-v4/nvethernet/nvethernet.ko"` directly.
The control node is `/dev/mgbe-pmd-mgbe0_0`, mode 0600. Leave the selected
kernel netdev down. Configure a compatible cabled peer and establish carrier;
the application waits briefly for PHY training and refuses to start without it.

```bash
drivers/mgbe/container.sh build/mgbe/tools/daqiri_config_validate \
  examples/mgbe/daqiri_mgbe.yaml
# The same validator accepts examples/mgbe/daqiri_mgbe_indirect.yaml.
# Set bench_tx.eth_src_addr to the local MAC and eth_dst_addr to the peer MAC.
# Select available application CPUs.
drivers/mgbe/container.sh --root \
  build/mgbe/examples/daqiri_bench_raw_gpudirect \
  examples/mgbe/daqiri_mgbe.yaml --seconds 10 --workload none
```

Use the standard TX/RX application with any of the `examples/mgbe/` configurations;
no MGBE-specific application is needed. The `bench_tx` and `bench_rx` sections
select queue IDs, application CPUs and peer addresses. Direct TX uses batch size
1; indirect TX uses the configured queue batch size. RX counts incoming frames,
and TX independently generates UDP traffic; configure the cabled peer to send
and receive the selected flows. The small-ring preset is a buffering choice;
use perftest for latency measurements. The manual TAP integration test below the
build's `tests/cpp/` directory remains available for an explicit echo check and
is neither installed nor registered with CTest.

Other applications use the normal DAQIRI lifecycle:
initialize, retrieve RX bursts/reserve TX, construct/send frames, explicitly free
RX bursts or canceled TX reservations, then shut down. A successful send consumes
the TX burst; an error retains it for explicit release. Free all outstanding
bursts before shutdown. Link loss faults the session and requires shutdown and
reinitialization; there is no automatic packet replay or copy-mode fallback.

```bash
# Stop the application first, releasing all open files and mappings.
drivers/mgbe/container.sh --root python3 drivers/mgbe/manage_module.py restore \
  --state "$PWD/build/mgbe-module.json"
```

Restoration reloads stock `nvethernet`, restores idle CoE and journaled MTUs,
ring sizes, offloads, coalescing, NAPI settings and IRQ affinities. Reapply your
pre-quiesce UP/address/NetworkManager settings and verify management connectivity.
The durable journal supports recovery after an interrupted session. The kernel
stops DMA before freeing mappings on application exit; never force-unload or
platform-unbind a driver with active mappings. Normal installed applications
can invoke the installed management script with host `sudo python3` instead of
the source-tree container wrapper.

## Correctness checks

Hardware-free TAP tests cover frame copies, concurrent producers/consumers, queue wrap,
backpressure, short-frame padding, worker faults and cleanup. The standalone
`mgbe_tap_stack_test` verifies real Linux ARP/ICMP responses, exclusive creation
and partial-failure cleanup. It creates a disposable network namespace before
assigning test addresses, requires root with `CAP_SYS_ADMIN`/`CAP_NET_ADMIN`,
and is not registered with CTest:

```bash
cmake -S drivers/mgbe -B build/mgbe-driver-tests -DBUILD_TESTING=ON
cmake --build build/mgbe-driver-tests -j
ctest --test-dir build/mgbe-driver-tests --output-on-failure
sudo build/mgbe-driver-tests/mgbe_tap_stack_test
```

The MGBE-enabled CTests cover configuration rejection before device acquisition,
RX ownership and out-of-order release, TX completion ownership/exhaustion,
direct ownership, concurrent indirect submissions, batching, partial RX timeouts,
mixed modes, worker faults/affinity failure, initialization failure and cleanup.
Driver mock-ring tests cover wraparound and payload reuse without hardware.
They do not establish wire delivery; use the native echo example with a cabled
peer for an installation smoke test. Neither tests nor builds load modules.

For cable-free DMA correctness validation, explicitly load the shim and run
`build/mgbe/tests/cpp/daqiri_mgbe_dma_test config.yaml [worker_cpu]` as root
(default worker CPU: 8). This standalone
hardware test enables internal MAC loopback through a test-only port adapter,
checks changing payloads across small/standard/jumbo frames and ring wraparound
in direct, indirect and mixed modes, including 32-packet TX batches. With a
multi-queue config, it tests each TX channel against every RX queue using
controlled RSS tables,
then closes each session. It is never registered with CTest, produces no
performance measurements, and does not establish cable/peer delivery. The
production `mgbe` engine continues to require carrier.

An intermittent first-frame RX visibility failure has been observed in cabled
runs on isolated cores. Its cause remains unresolved. A passing DMA or sustained
traffic test does not establish reliable cold startup; verify first-frame payload
integrity and timeout handling for the deployment as well.

Simultaneous four-interface MAC-loopback stress has also observed an early
packet loss alongside a MAC RX CRC counter increment. The full multi-port stress
matrix did not complete without errors; its cause is unresolved. Four-queue
single-port DMA and cabled delivery checks do not qualify sustained multi-port
operation or cold-start reliability.
