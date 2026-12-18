---
hide:
  - navigation
---

# Concepts

This page is the DAQIRI glossary. It defines the terms used across the
[API Guide](api-reference/index.md),
[Configuration Reference](api-reference/configuration.md), and
[tutorials](tutorials/system_configuration.md): **stream types and
endpoint URI schemes**, **GPUDirect**, **packet / burst / segment**,
**flow / queue**, **memory region**, **zero-copy ownership**,
**queue polling modes**, and **RX reorder**.

## Stream Types

DAQIRI exposes a single C++ API on top of several packet-I/O stacks. The
choice is configured per-application in YAML with:

- `stream_type`: the I/O stack family.
- endpoint URI schemes: `tcp://`, `udp://`, or `roce://` in
  `socket_config.local_addr` and `socket_config.remote_addr`.

The shipped Ethernet stream types use NICs as their hardware endpoint.
The experimental PCIe programmable-sensor path uses the same DAQIRI model for
3rd-party devices that sit directly on the PCIe bus, such as FPGAs, frame
grabbers,
or custom acquisition cards.

#### Engines

An **engine** is the library that *implements* a stream type. It is a
separate concept from `stream_type`: the stream type says *what* kind of
stream you want, the engine is the *implementation* behind it.

You normally never set an engine, since DAQIRI picks a sensible default from
the `stream_type` and the endpoint URI scheme:

| Stream | Default engine | Notes |
|---|---|---|
| `stream_type: "raw"` | **`ibverbs`** | MPRQ raw Ethernet via libibverbs/DevX (Mellanox/mlx5) |
| `stream_type: "raw"` with `engine: "dpdk"` | **`dpdk`** (opt-in) | DPDK kernel-bypass raw Ethernet |
| `stream_type: "socket"` with `udp://`/`tcp://` endpoints | **built-in Linux sockets** | always available, nothing to build |
| `stream_type: "socket"` with `roce://` endpoints | **`ibverbs`** | RDMA/RoCE via libibverbs |
| `stream_type: "pcie"` | **internal PCIe implementation (experimental)** | selected directly by stream type; no `engine:` value |

The engine concept exists so the implementation can be swapped without
changing the stream type. For example, raw Ethernet is served by the
`ibverbs` Multi-Packet/striding Receive Queue engine by default but can instead
use the `dpdk` engine by setting `engine: "dpdk"` on the stream. RoCE is served by the `ibverbs` engine,
and a future release could add a DOCA RDMA engine as an alternative for the
same `roce://` stream.

At build time, `DAQIRI_ENGINE` selects which optional engines are
compiled in (`dpdk`, `ibverbs`); Linux sockets are always available. PCIe is
enabled separately with `DAQIRI_ENABLE_PCIE`; DMA-BUF is an internal memory
registration mechanism, not an engine. See
[Getting Started](getting-started.md) for the build options.

With `DAQIRI_IBVERBS_DLOPEN=ON` (default `OFF`), raw ibverbs and RoCE load
versioned DAQIRI glue libraries and their system RDMA dependencies when the
engine initializes. Deploy the glue libraries alongside compatible RDMA shared
libraries; Linux UDP/TCP sockets do not need them. See
[runtime RDMA library deployment](tutorials/bare-metal-cmake-build.md#daqiri_ibverbs_dlopen-runtime-rdma-libraries)
for build requirements and library search paths.

### Raw Ethernet

*YAML:* `stream_type: "raw"`.

Kernel-bypass raw Ethernet. The application talks directly to NIC ring
buffers in user space, skipping the Linux network stack entirely. This
is the highest-performance path and the only one with hardware flow
steering (see [Flows](#flow) below). The default pure-libibverbs/DevX
Multi-Packet (striding) Receive Queue engine on Mellanox/mlx5 NICs packs many
packets into one pre-posted buffer to avoid per-packet allocation. Set
`engine: "dpdk"` to use the [DPDK](https://www.dpdk.org/) implementation instead.

Raw Ethernet requires an NVIDIA ConnectX-6 Dx or later NIC.
Packet pacing and timed transmission require ConnectX-7 or later.

#### Destination MAC resolution

A raw-Ethernet application constructs the complete layer-2 frame in user
space. Unlike a UDP or TCP socket send, that packet does not pass through the
Linux IP stack, so Linux does not automatically select a route, identify the
next hop, run ARP, or fill the destination MAC address. Merely configuring an
IP destination in the packet header is therefore insufficient: userspace
packet processing cannot rely on the kernel routing and neighbor tables being
consulted when the packet is transmitted.

The raw ibverbs engine provides `resolve_ipv4_mac()` as an explicit bridge to
Linux routing and ARP. After `daqiri_init()`, the application supplies a DAQIRI
port and IPv4 destination. DAQIRI asks Linux for the route constrained to that
port's kernel netdev and primary IPv4 source, resolves the gateway when the
route is off-link or the destination when it is on-link, and returns the
current six-byte next-hop MAC. An existing confirmed Linux neighbor entry
returns immediately. DAQIRI refreshes a stale entry before returning it;
otherwise Linux performs ARP while DAQIRI waits up to the caller's deadline.
This API is available only for the raw ibverbs engine. DPDK and the socket/RDMA
engines return `NOT_SUPPORTED`.

Resolution is deliberately a one-shot operation. DAQIRI does not maintain a
second neighbor cache, start a refresh thread, or change a MAC already placed
in application packet templates. For efficiency, resolve once and reuse the
result while the route and peer are stable. The application is responsible for
calling `resolve_ipv4_mac()` again when its refresh policy requires it—for
example after a link, peer NIC, gateway, route, or network-namespace change, or
after a transmission/reachability failure. Re-querying still uses Linux's
neighbor table and is inexpensive while its entry remains usable.

Automatic ARP also requires the NIC's control traffic to remain visible to the
kernel. If the raw ibverbs interface has DAQIRI RX queues, configure
`rx.flow_isolation: true` so DAQIRI installs only explicit application flow
rules and unmatched ARP traffic continues on the kernel path. A TX-only
interface with no `rx.queues` installs no DAQIRI RX catch-all and does not need
an `rx` section.

### Socket

*YAML:* `stream_type: "socket"`. The specific transport is chosen by endpoint
URI schemes:

- **`udp://`** / **`tcp://`**: Linux kernel UDP and TCP sockets. No NIC
  privileges required, no special hardware. Useful
  as a comparison baseline against the kernel-bypass paths and as a way
  to get first results on a system without an NVIDIA NIC. TCP and UDP RX queues
  use the smallest referenced memory-region `num_bufs` as their internal packet
  limit. When full, DAQIRI stops consuming socket data: TCP flow control reaches
  the sender, while UDP overflow is dropped by the kernel. See
  [Receive backpressure and queue sizing](benchmarks/socket_benchmarking.md#receive-backpressure-and-queue-sizing).
- **`roce://` endpoints**: RDMA over Converged Ethernet, using the
  open-source [`rdma-core`](https://github.com/linux-rdma/rdma-core)
  library. A server/client connection model, NIC-level reliable
  transport (RC), and in-order delivery. Primarily intended for
  workloads where **one** endpoint is a 3rd-party device (an FPGA, an
  instrument, or another customer-supplied black box) that already
  speaks RoCE. When both peers run DAQIRI, prefer an upper-layer
  library such as MPI, NCCL, or UCX rather than wiring RoCE directly.

A **one-sided RDMA operation** addresses a peer's registered memory using its
address and remote key (`rkey`). `RDMA_READ` places remote data into the caller's
local burst buffers; `RDMA_WRITE` places local data into remote memory. Neither
requires the peer to post a receive. Applications exchange memory descriptors
and coordinate buffer ownership explicitly. DAQIRI returns a local completion
for each read/write batch; plain reads/writes do not generate a peer receive
completion. **Write with immediate** (`RDMA_WRITE_IMM`) explicitly adds a 32-bit
receiver notification, consuming a posted receive credit. A zero-byte
write-with-immediate can notify after earlier plain writes on the same RC
connection. Arrival notification does not acknowledge application consumption;
buffer ownership still requires application coordination. See
[RDMA reads and writes](api-reference/cpp.md#rdma-reads-and-writes) and
[explicit notifications](api-reference/cpp.md#explicit-write-with-immediate-notifications).

### Runtime Named Endpoints

A **runtime named endpoint** is a process-local raw-ibverbs transmit
destination. It combines a unique name with an Ethernet/IPv4/UDP destination,
source addressing, and an MTU. Applications create endpoints after
`daqiri_init()`, resolve names to opaque `EndpointId` handles outside the hot
path, and select the TX queue when submitting each burst.

Named endpoints are distinct from the `udp://`, `tcp://`, and `roce://` URI
endpoints used by `stream_type: "socket"`. They apply only to raw Ethernet with
the `ibverbs` engine. Their packet buffers contain only the UDP payload; DAQIRI
inlines the cached Ethernet/IPv4/UDP header into the mlx5 send WQE. The queue may gather one through four segments after that inline network header.

Endpoint IDs remain valid until deletion or DAQIRI shutdown. Stale IDs are
rejected, including IDs retained across shutdown and reinitialization. See the
[C++ API usage](api-reference/cpp.md#runtime-named-endpoints-raw-ibverbs) and
[named-endpoints example](benchmarks/raw_benchmarking.md#runtime-named-endpoints-example).

### PCIe (experimental)

*YAML:* `stream_type: "pcie"`.

Path for sensors that appear directly on the PCIe bus, such as FPGAs, frame
grabbers, or custom acquisition cards. PCIe uses the normal DAQIRI burst API to
move data to or from DAQIRI-owned NVIDIA GPU `device` memory. Each interface has
up to eight RX and eight TX queues. Every queue binds exactly one distinct GPU
memory region and owns an independent work ring, completion ring, and doorbell.
PCIe queues provide parallelism and separation between memory regions; they do
not classify traffic, and PCIe flow steering does not exist.

DAQIRI exports the GPU allocation as a PCIe BAR1 DMA-BUF and passes it to the
board driver. Applications do not select DMA-BUF or `nvidia-peermem`, and an
`engine:` field is invalid for this stream type. The software-loopback provider
is included. A board-specific character driver and 3rd-party device
implementation of the completion protocol are required for hardware use and are outside the
repository. See [PCIe / GPUDirect Benchmarking](benchmarks/pcie_benchmarking.md).

### Choosing a stream type

The right choice depends on packet size, batch size, latency target,
whether you need ordering or hardware reliability, and what the other
end of the link looks like. DAQIRI's job is to make swapping among them
a configuration change rather than a code change.

For a use-case-driven decision tree (baseline throughput, GPU reorder,
header-data split, multi-queue flow steering, packet recording, RDMA,
sockets), see
[Choosing an example config](tutorials/configuration-walkthrough.md#choosing-an-example-config)
in the configuration walkthrough.

??? example "Support and testing"

    The DAQIRI library integration testing infrastructure is under active
    development. As such:

    - **Raw Ethernet** (`stream_type: "raw"`) is supported, distributed
      with the DAQIRI library, and is the only stream type actively
      tested at this time.
    - **Socket: UDP / TCP** (`stream_type: "socket"` with `udp://` /
      `tcp://` endpoints) is supported and distributed. Integration testing is
      under development.
    - **Socket: RoCE** (`stream_type: "socket"` and
      `roce://` endpoints) is supported and distributed. Integration
      testing is under development.
    - **PCIe (experimental)** (`stream_type: "pcie"`) includes a software-loopback provider.
      Hardware qualification awaits a conforming board driver and 3rd-party
      device implementation, such as an FPGA bitstream.

## GPUDirect

**GPUDirect** allows the NIC to read and write data from/to a GPU
without staging it through system memory first. That decreases CPU
overhead and significantly reduces latency. An implementation of
GPUDirect is supported by every DAQIRI stream type.

The two paths look like this:

```mermaid
flowchart LR
    subgraph withGPUDirect [With GPUDirect]
        nicA[NIC] -->|"PCIe peer-to-peer DMA"| gpuA[GPU memory]
    end
    subgraph withoutGPUDirect [Without GPUDirect]
        nicB[NIC] -->|"DMA"| cpuB[CPU staging buffer] -->|"cudaMemcpy"| gpuB[GPU memory]
    end
```

The GPUDirect path skips the CPU-side staging buffer and the
`cudaMemcpy` that goes with it.

!!! warning

    GPUDirect is only supported on RTX GPUs and Data Center GPUs. It is
    not supported on GeForce cards.

??? info "How does that relate to peermem or dma-buf?"

    There are two kernel interfaces to enable GPUDirect:

    - The [`nvidia-peermem`](https://docs.nvidia.com/cuda/gpudirect-rdma/)
      kernel module, distributed with the NVIDIA DKMS GPU drivers.
        - Supported on Ubuntu kernels 5.4+, deprecated starting with kernel
          6.8.
        - Supported on NVIDIA-optimized Linux kernels, including IGX OS and
          DGX OS.
        - Supported by all MOFED drivers (requires rebuilding `nvidia-dkms`
          drivers afterwards).
    - [`DMA Buf`](https://docs.kernel.org/driver-api/dma-buf.html),
      supported on Linux kernels 5.12+ with NVIDIA open-source drivers
      515+ and CUDA toolkit 11.7+.

    The DPDK that ships in the DAQIRI container is patched with dma-buf
    support, so the `nvidia-peermem` kernel module is **not required**
    inside the container.

For step-by-step system setup, see the
[System Configuration tutorial](tutorials/system_configuration.md#enable-gpudirect).

## Packets, Bursts, and Segments

DAQIRI is a batch processing library. Packets are received from DAQIRI
and sent to DAQIRI in batches called **bursts**. Larger bursts can
increase throughput at the expense of latency, while smaller bursts decrease
latency but cap total throughput because of the per-burst processing
overhead. The terms below appear throughout the API, configuration, and
code paths.

### Packet

A **packet** is a single, contiguous block of memory representing
either received data or data to transmit. Packets can be far larger
than an Ethernet MTU in some cases (for example with `roce://`, `tcp://`, or
`udp://` endpoints); the underlying stack fragments and
reassembles them on the wire transparently.

### Burst (`BurstParams`)

A **burst** is the metadata container DAQIRI uses to describe a batch
of packets being transmitted or received. The C++ type for a burst is
`BurstParams`. It is intentionally opaque, so applications use helper
functions (`get_packet_ptr`, `get_packet_length`, `get_num_packets`,
...) to inspect or modify it rather than touching its fields directly.

### Segment

A **segment** is one contiguous memory region inside a packet. A packet
can have one segment or multiple segments:

- **Single segment**: the whole packet fills one contiguous region.
- **Multiple segments**: each segment is assigned to a different memory
  region. The memory regions can be of any kind (CPU or GPU) in any
  order. A common use case is *header-data split* (HDS) below.

Each GPU device-memory region records the CUDA context that owns its
allocation. When regions target different GPUs, DAQIRI temporarily activates
each target GPU's primary context and restores the context that was current on
entry. This preserves application-created and MPS contexts while allowing
independent regions to use different GPUs. Cleanup similarly activates each
region's recorded context only for the duration of the corresponding free.

### Header-Data Split (HDS)

The raw ibverbs RX engine supports up to four separate memory regions per packet,
including two CPU regions followed by a GPU region. Regions receive bytes in queue
list order, with each split defined by the region's configured buffer size. Buffer
alignment padding changes allocation strides, not packet boundaries. Short packets
report zero length for any unused trailing segments.

**Header-data split** is the canonical multi-segment configuration:
headers go to CPU memory (segment 0), payload goes to GPU memory
(segment 1). This keeps the GPU payload path zero-copy for downstream
GPU workloads while still letting the CPU parse and steer on the
headers.

Use HDS when the application needs to inspect headers (UDP
source/destination ports, application-layer sequence numbers, etc.) but
the bulk of the data is meant for the GPU.

<div class="packet-diagram" markdown="1">
![Header-data split](images/packet_diagrams/hds/header-data-split.webp)
</div>

## Flows and Queues

These two terms describe how packets are routed from the wire into the
right application buffer.

### Queue

A **queue** is a NIC-side buffer that an application reads from (RX) or
writes to (TX). By default, each queue is assigned a CPU core in the YAML
for DAQIRI to service. Queues and cores are not strictly one-to-one: one
core can service multiple queues.

A queue points at one or more *memory regions*, which hold its packet
buffers (CPU hugepages, GPU device memory, or pinned host memory).

### Queue Polling Modes (`poll_mode`)

With packet processing there is an inverse relationship between bandwidth and latency. This is mainly for two reasons:

1) Batching packets allows more optimizations, but takes longer to wait
2) Larger packet sizes are more efficient for higher bandwidth, but take longer to transmit and receive

DAQIRI allows users to select whether to prefer higher bandwidth or lower latency on a per-queue basis. A typical 
use case for this would be high bandwidth for data plane, and low latency for control plane. Note that these are extreme definitions of high bandwidth and low latency. DAQIRI already provides extremely low latency and high bandwidth by bypassing the Linux kernel, regardless of the setting. Choosing low latency may save low single digit microseconds per packet.

The `poll_mode` setting is used by choosing either indirect for high bandwidth, or direct for low latency by choosing which thread polls the NIC. `indirect` mode is chosen by default to favor high bandwidth and batching.

| Mode | Who services the queue? | Best suited for |
|---|---|---|
| `indirect` | A DAQIRI worker running on the queue's configured `cpu_core` | General use, batching, highest bandwidth |
| `direct` | The application thread calling the RX or TX API | The lowest single-packet latency when the application can dedicate one thread to each queue |

In **indirect mode**, the application and DAQIRI worker exchange bursts. The
queue requires `cpu_core` and `batch_size`; RX queues may also use `timeout_us`
to return a partial batch. `indirect` mode also allows more processing jitter in the application threads by using a zero-copy ring in between DAQIRI and the user. This is the existing behavior and is supported by
all applicable engines.

The DPDK engine permits multiple RX queues to share one worker core and multiple
TX queues to share one worker core. An RX queue worker and a TX queue worker
cannot share the same `cpu_core`, because DPDK permits only one remote worker
function per lcore; such configurations are rejected during validation.

In **direct mode**, there is no worker between the application and the queue.
The application thread performs the queue work as part of its normal API calls:

- Raw ibverbs direct RX returns all packets currently ready, up to 256, without waiting.
  An empty poll returns `Status::NOT_READY`.
- Direct TX accepts exactly one packet per `BurstParams`. A successful
  `send_tx_burst()` means the packet was submitted; the application must not
  access that burst afterward.
- Exactly one application thread must own each direct queue. A raw ibverbs direct TX queue
  may have only one acquired-but-unsubmitted packet at a time.

Direct mode is available for the raw `ibverbs` engine and the RDMA engine
(`roce://` endpoints). A direct queue must omit `cpu_core`, `batch_size`, and,
for RX, `timeout_us`. Raw direct RX does not support reorder configurations.
Direct and indirect queues may be mixed on the same interface.

RDMA pairs RX and TX queues by list position and supports selecting their modes
independently. Direct RECEIVE postings and SEND submissions contain one packet.
`get_rx_burst(&burst, conn_id, server)` polls the direct completion queues and
returns one RX or TX completion per successful call. The application retains
buffers until their completion and then frees them using the usual RDMA burst
APIs. When both directions are direct, no data-path worker is created and the
same application thread must own both directions. Returned completion handles
can be reused with their existing registered buffers; retain them until SEND or
RECEIVE completion and free them only when finished.
Small direct SENDs from `huge` or `host_pinned` memory use inline payloads when
they fit the QP's inline capacity (128 bytes requested); GPU payloads use DMA.

Direct mode removes the cross-thread handoff that can add latency, but it also
makes application scheduling part of packet I/O. If the application thread is
descheduled, blocked, or busy doing other work, packet processing for that queue
stops until it calls DAQIRI again. Use indirect mode when steady progress or
batch throughput matters more than minimum latency.

See the [RX queue](api-reference/configuration.md#queues) and
[TX queue](api-reference/configuration.md#queues_1) configuration references
for the complete field rules.

### Flow

A **flow** is a match pattern paired with one or more actions. The
common RX action is to steer matching packets into one queue or a list of
queues. For
example, all UDP-destination-port-4096 packets can be routed into a
queue backed by GPU memory. Matching and the resulting actions both run
entirely in NIC hardware.

Flow rules are only available in Raw Ethernet (`stream_type: "raw"`).

A flow's match can combine fields such as `udp_src`, `udp_dst`, and
`ipv4_len`; multiple flows can target the same queue, and the matching
flow's ID is available at runtime so the application can distinguish them.

Flows can be static or dynamic. Static flows are configured under
`rx.flows` in the YAML and keep their configured IDs for the process lifetime.
Dynamic RX flows are added after `daqiri_init()` with `add_rx_flow_async()` or
`add_rx_flows_async()`; their non-zero `FlowId`s are allocated by DAQIRI,
returned in the add completion, and used as the packet marks returned by
`get_packet_flow_id()`. Batch adds complete with a single operation result whose
flow IDs are in input order. Only dynamic flows can be deleted dynamically. TX
dynamic flows are not part of v1.

Raw DPDK and raw ibverbs flows can also use ordered `actions:` for hardware VLAN
pop/push and VXLAN, GRE, or NVGRE decap/encap. RX decap/pop actions deliver
post-decap packets to application buffers, while TX encap/push actions leave
application buffers as pre-encap packets and change only the wire frame.
Dynamic RX flows use the same ordered action model for runtime decap/pop rules,
while TX transform flows remain static startup configuration.

The raw ibverbs engine also supports runtime memory-region and queue lifecycles.
New queues are inactive from a traffic-routing perspective until a dynamic flow
targets them. Queue deletion drains outstanding packet ownership before
destroying its DevX objects; an application-held burst therefore delays the
delete completion. A memory region cannot be deleted while any live or draining
queue or software/hardware reorder output references it. Static startup flows
are immutable and keep their target queues from being removed.

A queue action with two or more queue IDs enables **receive-side scaling
(RSS)**. The NIC computes a Toeplitz hash from the IPv4/UDP five tuple and uses
it to select one requested queue. This is flow-affine: every packet in an
unchanged flow stays on one queue, preserving per-flow ordering. RSS is not
packet striping, so roughly even queue packet counts require enough distinct
tuples with reasonably balanced traffic. Tunnel-decap rules hash the inner
tuple; flex-item rules still hash the IPv4/UDP tuple rather than the flex value.
eCPRI flows do not support multi-queue RSS.

### Flow Steering

**Flow steering** is the NIC-level mechanism that classifies an
incoming packet against the configured flows and writes it into a selected
queue's buffer, entirely in hardware. Multi-queue RX can use separate scalar
rules or one RSS rule for parallel processing.

For Raw Ethernet, flow steering is implemented on top of RTE Flow in the
DPDK engine and mlx5 Direct Rules in the ibverbs engine. Flow rules are
programmed during `daqiri_init()`; initialization fails if the NIC
rejects a rule. The YAML options are documented in
[Configuration YAML Reference → Flows](api-reference/configuration.md#flows).

<div class="packet-diagram" markdown="1">
![Flow steering](images/packet_diagrams/flow_steering/flow-steering.webp)
</div>

## Timed Transmission and Receive Timestamps

DAQIRI uses PTP epoch nanoseconds in the `CLOCK_REALTIME` domain for both timed
transmission and receive timestamps.

When hardware receive timestamps are enabled, applications use
`get_packet_rx_timestamp()` to read each packet's PTP epoch-nanosecond timestamp.
Raw ibverbs devices that support mlx5 real-time CQ timestamps produce that
representation directly; devices without that capability use the default mlx5
device-clock CQ format, which DAQIRI converts internally before returning the
timestamp. Applications never handle raw device-clock ticks.

Raw Ethernet transport is supported on ConnectX-6 Dx and later. Packet pacing
and precise timed transmission require ConnectX-7 or later. For timed
transmission, applications pass the desired PTP epoch-nanosecond value directly
to `set_packet_tx_time()`.

**WARNING: PTP synchronization is required.** The host and NIC clocks must be
synchronized, for example with `ptp4l` and `phc2sys`. DAQIRI does not validate
that synchronization is working. Without it, receive timestamps and scheduled
transmit times are invalid and may behave unpredictably.

## Memory Regions

A **memory region** is a named pool of buffers where packet data lives.
Memory regions are declared at the top of the YAML and referenced by
name from each queue.

The kind of a memory region determines whether packet data ends up on
the CPU or the GPU:

- `huge`: CPU hugetlb memory (recommended for CPU buffers). This is an explicit
  allocation requirement: initialization fails if a compatible hugepage pool
  cannot satisfy the DAQIRI-owned region. DAQIRI never substitutes regular or
  transparent-hugepage memory. Raw ibverbs packs DAQIRI-owned startup `huge`
  regions with the same NUMA affinity into a shared arena while registering
  each region separately. External bindings remain the caller's responsibility.
- `device`: GPU VRAM (discrete GPUs, requires GPUDirect via peermem or
  DMA-BUF).
- `host_pinned`: pinned CPU pages allocated via `cudaHostAlloc`.
  Recommended on integrated GPUs (NVIDIA GB10 / DGX Spark), where the
  NIC cannot peer-DMA into device memory.
- `host`: regular CPU memory (not recommended for hot paths).
- `null`: discards a packet span in raw ibverbs RX without allocating storage. The segment
  reports a null pointer and the discarded length; release the burst normally. See the
  [configuration details](api-reference/configuration.md#example-discard-headers-before-retaining-the-payload).


For packet buffers with fixed-size slots, `buf_size` dictates the largest
contiguous chunk that can be stored in a single *segment*. For example,
with a 60-byte region the first 60 bytes of each packet land in that
segment before the remainder spills into the next region in the
queue's list. Region buffers can be much larger than a single Ethernet
frame for fragmented transports (for example, `roce://`).

The TCP socket engine uses a single region per device RX queue. Its
`buf_size` and `num_bufs` size the queue's DMA-BUF pool, and Linux determines
the size of each fragment delivered to DAQIRI. [TCP device RX pool sizing](tutorials/tcp-gpudirect.md#rx-pool-and-stream-framing).

The experimental PCIe stream uses one dedicated `device` memory region per
queue. That region is exclusive to its queue, direction, and interface. PCIe
payloads use device memory and a single segment.

Combining memory regions on a single queue is how *header-data split*
is expressed in the YAML: queue 0's first memory region is a `huge` CPU
pool (for headers, segment 0); its second region is a `device` GPU pool
(for payload, segment 1).

With the raw ibverbs engine, memory regions can also be created after
initialization from a `MemoryRegionConfig`, either as DAQIRI-owned storage or
as registered application-owned storage. A region can be removed only after
all queues and reorder outputs that reference it have been removed. This makes
live migration explicit: create the replacement region and queue, redirect
dynamic flows, drain the old queue, and then remove the old region.

## Zero-Copy Ownership

DAQIRI is designed around zero-copy packet delivery. When a receive API
returns packet data, the application is reading the buffers the NIC
DMA'd into. The API passes pointers and metadata, not copies.

That zero-copy model makes **buffer release part of the API contract**.
Applications must free RX bursts after processing and free or send TX
bursts after allocation. Holding bursts indefinitely drains DAQIRI's
buffer pools and can lead to `NO_FREE_BURST_BUFFERS`,
`NO_FREE_PACKET_BUFFERS`, queue drops, or stalled TX.

Raw ibverbs indirect TX can opt into **shared segment storage**. A cloned burst
owns private CPU header segments and references selected existing segments,
such as one GPU payload. Each send owns its references until local TX completion;
cancelling an unsent descriptor releases its references too. Storage is reusable
only after its last reference is released. This permits two different network and
message headers followed by the same final payload, across up to four segments.
Shared bytes are immutable while referenced. See
[Shared TX segments](api-reference/cpp.md#shared-tx-segments).

For PCIe RX, freeing a packet is also the credit that permits the 3rd-party device to
overwrite its slot again; finish all CUDA reads first. For PCIe TX,
`send_tx_burst()` permits the 3rd-party device to read the slot; finish all CUDA writes
first. The slot is not reusable until the 3rd-party device posts a read completion. See the
[PCIe ownership contract](benchmarks/pcie_benchmarking.md#buffer-ownership-and-cuda-ordering).

When to call each `free_*` function is documented in the
[C++ API Usage page](api-reference/cpp.md#rx-step-3-free-buffers).

The backing allocation may be DAQIRI-owned or application-owned. For application-owned regions,
the caller binds an address and capacity to a configured region name during initialization.
DAQIRI owns the temporary NIC registration and packet-pool bookkeeping; the caller retains the
allocation and its CUDA context until shutdown finishes. DAQIRI never frees externally bound
memory.

## RX Packet Aggregation and Reorder

DAQIRI can perform packet aggregation and reordering on RX through
`rx.reorder_configs`. Software reorder remains the default:

- **GPU reorder configs** copy selected packet payloads into a configured
  output memory region and deliver the result as one *reordered
  aggregate burst*.
- **CPU reorder configs** provide the same aggregate-burst model for
  CPU-addressable packet and output memory.
- **Hardware reorder configs** (`reorder_engine: hw`) use the raw ibverbs engine's mlx5 flex
  parser and flow steering to make the NIC DMA each payload directly into its final aggregate
  slot. A host poller consumes CQEs and publishes the burst after the batch is complete; no DPA or
  reorder-copy kernel is involved. The destination may be CPU or GPU memory.

Hardware reorder is an explicit, hardware-specific optimization for ConnectX-7 or newer NICs. It
requires a cyclic sequence/address value over the finite output ring because the current mlx5
rules use exact 32-bit programmable-sample matches. Use software reorder for wide monotonic
sequence fields, data-type conversion, or unsupported hardware.
Direct-placed slots remain caller-owned until the aggregate burst is freed: DAQIRI withholds their
replacement receive credits, so retaining a burst backpressures that batch and can cause drops on
the next sequence cycle.

All reorder engines apply the queue's `timeout_us` from the first observed packet. On expiry,
`missing_action: drop` discards the batch, while `missing_action: passthrough` publishes the
aggregate with a timeout flag and a missing-slot bitmap. Hardware reorder resets the batch's RQs
before either action so no late DMA can touch the output.

This is the path to use when packets arrive out of order (e.g. across
multiple NIC queues) and need to be reassembled into a single, contiguous
GPU buffer before downstream processing.

<div class="packet-diagram" markdown="1">
![GPU packet reorder](images/packet_diagrams/reorder/packet-reorder.webp)
</div>

Each reorder config currently operates on a single memory domain, either
GPU-only or CPU-only. Reordering packets whose segments span two memory
regions (for example, an HDS pair with CPU-side headers and GPU-side
payloads) is not yet supported but is planned.

See [Configuration YAML Reference → RX Reorder Configs](api-reference/configuration.md#rx-reorder-configs)
for the configuration constraints and
[C++ API Usage → Reordered RX bursts](api-reference/cpp.md#reordered-rx-bursts)
for how to consume them from C++.

## See also

- [API Guide](api-reference/index.md): the 6-step DAQIRI application
  lifecycle, with links into the language API.
- [Configuration YAML Reference](api-reference/configuration.md): every
  YAML key, its type, and its valid values.
- [C++ API Usage](api-reference/cpp.md): initialization, RX/TX, file
  writes, utilities, and the C++ function reference.
- [System Configuration tutorial](tutorials/system_configuration.md):
  the hardware and OS setup the concepts above depend on.
