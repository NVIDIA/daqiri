---
hide:
  - navigation
---

# Socket and RDMA Benchmarking

Use this page when the peer transport is TCP, UDP, or RoCE/RDMA. These benchmarks use the Linux networking stack for TCP/UDP and RDMA verbs for RoCE, so the same client/server namespace shape is useful for proving that traffic leaves the host through the expected NIC path.

For new unpaced two-port bandwidth baselines on one host, use the [standalone cabled benchmark harness](perftest.md#sweep-cabled-roce-tcp-and-udp-bandwidth). The example configurations and workflows below also cover the published large-message profiles and application workloads.

For **two-host Spark cross-cable** tests (not netns), RoCE/RDMA needs kernel reachability to the peer. Set up the host routes on both machines as shown in [System Configuration → Cross-host variant](../tutorials/system_configuration.md#cross-host-variant-two-sparks) before running `daqiri_bench_rdma` with the generated client and server configs. The setup script permits dynamic ARP or an optional static neighbor.

Make sure to [build DAQIRI](../getting-started.md#build-the-daqiri-library) with the `ibverbs` engine first (for the RoCE/RDMA benchmark); Linux UDP/TCP sockets are always available.

## Protocol choices

| Transport | YAML selector | Benchmark executable | Typical reason to use it |
|---|---|---|---|
| TCP | `stream_type: "socket"` with `tcp://` endpoint URIs | `daqiri_bench_socket` | Baseline against normal Linux streams or test a TCP-speaking peer. |
| UDP | `stream_type: "socket"` with `udp://` endpoint URIs | `daqiri_bench_socket` | Datagram baseline against Linux networking. UDP payloads must be at most `65507` bytes. |
| RoCE/RDMA | `stream_type: "socket"` and `roce://` endpoint URIs | `daqiri_bench_rdma` | Compare DAQIRI RDMA verbs against tools such as `ib_send_bw` or `ib_write_bw`. |

## Build and launch a test shell

Build the socket and RDMA benchmarks inside the DAQIRI container:

```bash
docker run --rm --privileged --network=host --gpus all --ipc=host \
  --user "$(id -u):$(id -g)" \
  -v /dev/hugepages:/dev/hugepages \
  -v "$PWD:/work" \
  -w /work daqiri:local \
  bash -lc 'cmake -S . -B build-socket-rdma \
    -DBUILD_SHARED_LIBS=ON \
    -DDAQIRI_BUILD_PYTHON=OFF \
    -DDAQIRI_ENGINE="dpdk ibverbs" &&
    cmake --build build-socket-rdma \
      --target daqiri_bench_socket daqiri_bench_rdma -j"$(nproc)"'
```

Run the benchmark setup commands as root. The easiest path is a privileged, host-networked DAQIRI container:

```bash
docker run --rm -it --privileged --network=host --pid=host --ipc=host \
  --gpus all \
  -v "$PWD:/work" \
  -v /tmp:/tmp \
  -w /work daqiri:local bash
```

Install network tools inside the container if needed:

```bash
apt-get update
apt-get install -y iproute2 iputils-ping ethtool iperf3 rdma-core ibverbs-utils
```

## Create isolated namespaces

Choose one transmit-facing interface and one receive-facing interface. The example below uses the Spark pair that was verified to increment physical counters on the tested system. Adjust names, IPs, and MAC addresses on other machines.

```bash
CLIENT_NS=dq_wire_client
SERVER_NS=dq_wire_server

CLIENT_IF=enp1s0f0np0
SERVER_IF=enp1s0f1np1

CLIENT_IP=10.250.0.1
SERVER_IP=10.250.0.2

CLIENT_MAC=4c:bb:47:2a:ea:ed
SERVER_MAC=4c:bb:47:2a:ea:ee

MTU=9082
```

Create namespaces and pin routes to the physical interfaces:

```bash
ip netns delete "$CLIENT_NS" >/dev/null 2>&1 || true
ip netns delete "$SERVER_NS" >/dev/null 2>&1 || true

ip addr flush dev "$CLIENT_IF" || true
ip addr flush dev "$SERVER_IF" || true

ip netns add "$CLIENT_NS"
ip netns add "$SERVER_NS"

ip link set "$CLIENT_IF" netns "$CLIENT_NS"
ip link set "$SERVER_IF" netns "$SERVER_NS"

ip -n "$CLIENT_NS" addr add "$CLIENT_IP/24" dev "$CLIENT_IF"
ip -n "$SERVER_NS" addr add "$SERVER_IP/24" dev "$SERVER_IF"

ip -n "$CLIENT_NS" link set lo up
ip -n "$SERVER_NS" link set lo up
ip -n "$CLIENT_NS" link set "$CLIENT_IF" mtu "$MTU" up
ip -n "$SERVER_NS" link set "$SERVER_IF" mtu "$MTU" up

ip -n "$CLIENT_NS" route add "$SERVER_IP/32" dev "$CLIENT_IF"
ip -n "$SERVER_NS" route add "$CLIENT_IP/32" dev "$SERVER_IF"

ip -n "$CLIENT_NS" neigh replace "$SERVER_IP" \
  lladdr "$SERVER_MAC" dev "$CLIENT_IF" nud permanent
ip -n "$SERVER_NS" neigh replace "$CLIENT_IP" \
  lladdr "$CLIENT_MAC" dev "$SERVER_IF" nud permanent
```

Verify the route and a short control packet:

```bash
ip -n "$CLIENT_NS" route get "$SERVER_IP" from "$CLIENT_IP"
ip -n "$SERVER_NS" route get "$CLIENT_IP" from "$SERVER_IP"
ip netns exec "$CLIENT_NS" ping -c 1 -W 1 "$SERVER_IP"
```

The route output should name the namespace interface, not `lo`.

!!! note "RDMA device visibility"

    On most RoCE setups, the RDMA device follows the netdev/GID association used by the namespace. If `ibv_devinfo` or `rdma link show` inside a namespace cannot see the expected device, move the matching RDMA device into the namespace with `rdma dev set <rdma_device> netns <namespace>`, or run the RDMA benchmark in the host namespace and still verify the same physical counters.

## Prove the pair hits the wire

Capture directional PHY counters before and after a short transfer. For one-way client-to-server traffic:

```bash
ip netns exec "$CLIENT_NS" ethtool -S "$CLIENT_IF" | \
  grep -E 'tx_packets_phy|tx_bytes_phy|tx_vport_unicast'
ip netns exec "$SERVER_NS" ethtool -S "$SERVER_IF" | \
  grep -E 'rx_packets_phy|rx_bytes_phy|rx_vport_unicast'
```

Use `iperf3` as a quick proof before running DAQIRI:

```bash
ip netns exec "$SERVER_NS" iperf3 -s -B "$SERVER_IP" -1 &
sleep 1
ip netns exec "$CLIENT_NS" iperf3 -c "$SERVER_IP" -B "$CLIENT_IP" -t 2 -P 1
wait
```

Then check the counters again. Treat the result as on-wire only when the client `tx_packets_phy` and server `rx_packets_phy` counters increase by matching packet counts. If only vport counters move, pick a different port pair.

For a measured run, use the sender's active interval as the measurement window
and omit partial `mlnx_perf` samples while the processes start and stop. Keep
the requested UDP pacing rate, delivered application payload rate, and physical
wire rate as separate values. Matching PHY counts prove the path, but the
application and transport counters determine whether the data was delivered:

- For UDP, require matching application TX/RX packet and byte totals and no
  increase in `Udp: InErrors`, `RcvbufErrors`, IP reassembly failures, or NIC
  receive discards.
- For TCP, report delivered and achieved rates and retain retransmission and
  socket-error counters. Flow control may reduce the achieved rate without
  producing application loss.
- For RoCE/RDMA, require non-zero send and receive completions with no RDMA-CM,
  completion-queue, retry, or queue-resource errors. Record the TX/RX depths and
  backing buffer counts with the result.

## Run the Linux socket benchmark

The shipped configs run both endpoints on `127.0.0.1` and are useful for a smoke test:

```bash
./build-socket-rdma/examples/daqiri_bench_socket \
  examples/daqiri_bench_socket_udp_tx_rx.yaml \
  --seconds 10 --mode both

./build-socket-rdma/examples/daqiri_bench_socket \
  examples/daqiri_bench_socket_tcp_tx_rx.yaml \
  --seconds 10 --mode both
```

### Receive backpressure and queue sizing

DAQIRI bounds each TCP or UDP RX queue by the smallest `num_bufs` value among
the memory regions referenced by that queue. The limit counts packets, not
bursts. Each successful TCP `recv()` becomes one DAQIRI packet; each UDP
datagram is one packet even when `recvmmsg()` coalesces several datagrams into
one burst. A packet consumes capacity until the application calls
`get_rx_burst()` to remove its containing burst from the internal queue. For
example, this queue allows at most 64 received packets to wait inside DAQIRI:

```yaml
memory_regions:
- name: "TCP_RX"
  kind: "host"
  affinity: 0
  num_bufs: 64
  buf_size: 1052672

interfaces:
- name: tcp_server
  address: 10.250.0.2
  socket_config:
    mode: server
    local_addr: "tcp://10.250.0.2:6001"
  rx:
    queues:
    - name: "TCP_RX_Queue"
      id: 0
      cpu_core: 8
      batch_size: 1
      memory_regions: ["TCP_RX"]
```

When all slots are occupied, the receive thread stops consuming from the kernel
socket. For TCP, the kernel receive window contracts and eventually slows or
blocks the sender. This is normal TCP flow control: a sustained slow
GPU/application consumer should reduce achieved throughput instead of causing
DAQIRI's internal queue to grow until the process runs out of memory. An idle
TCP connection waits for readable data without reserving a slot, so it does not
prevent an active connection sharing the endpoint queue from receiving.

UDP has no sender backpressure. When its DAQIRI queue is full, the receive thread
stops calling `recvmmsg()`. The bounded kernel socket receive buffer then fills
and the kernel drops excess datagrams. If only part of a configured UDP
`batch_size` remains available, DAQIRI passes that smaller count to `recvmmsg()`;
the internal packet backlog therefore never exceeds `num_bufs`.

Choose `num_bufs` according to the amount of receive jitter to absorb:

- Increase it to tolerate longer temporary compute stalls, at the cost of more
  queued payload memory and later backpressure.
- Decrease it to apply TCP backpressure or UDP kernel dropping sooner and reduce
  the maximum internal backlog. A value of `1` permits one waiting packet.
- Size from observed `recv()` chunks, not application message count. TCP is a
  byte stream, so one application write is not guaranteed to equal one DAQIRI
  burst.

The bound covers packets waiting inside DAQIRI. It does not include bytes or
datagrams still in the kernel socket receive buffer, or bursts already returned
to and retained by the application. The application must continue to free every
received burst after processing it. TCP `rx.queues[].batch_size` does not change
this bound; the socket TCP path surfaces one packet per `recv()` chunk. UDP
`rx.queues[].batch_size` controls coalescing only and does not multiply the
`num_bufs` limit.

For an on-wire namespace test, generate separate server and client YAML files
with [`gen_daqiri_config.py socket-pair`](../config-generation.md#generate-udp-tcp-or-roce-roles).
Check the endpoint URI scheme, namespace IPs, server port, `max_payload_size`,
memory-region `buf_size`, and benchmark `message_size` in the generated files
before running.

For UDP, `rx.queues[].cpu_core` pins the DAQIRI socket I/O thread that drains
`recvmmsg()`. The separate `socket_bench_*.cpu_core` pins the application worker
that consumes the resulting bursts. Assign different CPUs when measuring the
receive path without intentional time-sharing. `rx.queues[].batch_size` controls
the maximum number of datagrams coalesced into one DAQIRI burst (up to 32).
Set `socket_config.remote_addr` on a UDP server to identify its expected client;
this lets the kernel reject other senders and permits receive batches larger than
one datagram.
For a cross-host scaling measurement, place each receive-I/O/worker pair within
one performance cluster and record that placement with the result. The two-link
UDP sweep uses one flow per link at two pairs, two flows per link at four pairs,
and four flows per link at eight pairs. The eight-pair point consumes 16 pinned
CPUs per host: eight receive-I/O threads and eight application workers.

Applications can tune the underlying TCP/UDP socket after resolving a connection ID
with `socket_connect_to_server()` or `socket_get_server_conn_id()`. Use
`socket_setsockopt(conn_id, level, optname, optval, optlen)` with the integer
constants from your system headers.

Server-side UDP template:

```yaml
%YAML 1.2
---
daqiri:
  cfg:
    version: 1
    stream_type: "socket"
    master_core: 3
    debug: false
    log_level: "info"
    memory_regions:
    - name: "DATA_SOCKET_SERVER"
      kind: "host"
      affinity: 0
      num_bufs: 1024
      buf_size: 65507
    interfaces:
    - name: udp_server
      address: 10.250.0.2
      socket_config:
        mode: server
        local_addr: "udp://10.250.0.2:5021"
        remote_addr: "udp://10.250.0.1:5121"
        max_payload_size: 65535
      rx:
        queues:
        - name: "RX_Queue"
          id: 0
          cpu_core: 8
          batch_size: 32
          memory_regions: ["DATA_SOCKET_SERVER"]
      tx:
        queues:
        - name: "TX_Queue"
          id: 0
          cpu_core: 7
          batch_size: 1
          memory_regions: ["DATA_SOCKET_SERVER"]

socket_bench_server:
  server: true
  send: false
  receive: true
  cpu_core: 9
  iterations: 1000000000
  message_size: 65507
  server_address: 10.250.0.2
  client_address: 10.250.0.1
  server_port: 5021
```

Client-side UDP template:

```yaml
%YAML 1.2
---
daqiri:
  cfg:
    version: 1
    stream_type: "socket"
    master_core: 3
    debug: false
    log_level: "info"
    memory_regions:
    - name: "DATA_SOCKET_CLIENT"
      kind: "host"
      affinity: 0
      num_bufs: 1024
      buf_size: 65507
    interfaces:
    - name: udp_client
      address: 10.250.0.1
      socket_config:
        mode: client
        local_addr: "udp://10.250.0.1:5121"
        remote_addr: "udp://10.250.0.2:5021"
        max_payload_size: 65535
      rx:
        queues:
        - name: "RX_Queue"
          id: 0
          cpu_core: 8
          batch_size: 32
          memory_regions: ["DATA_SOCKET_CLIENT"]
      tx:
        queues:
        - name: "TX_Queue"
          id: 0
          cpu_core: 7
          batch_size: 1
          memory_regions: ["DATA_SOCKET_CLIENT"]

socket_bench_client:
  server: false
  send: true
  receive: false
  cpu_core: 9
  iterations: 1000000000
  message_size: 65507
  server_address: 10.250.0.2
  client_address: 10.250.0.1
  server_port: 5021
```

For TCP, change each endpoint URI scheme from `udp://` to `tcp://` in both files. For UDP, keep `message_size` at or below `65507`.

Run the server and client in their namespaces:

```bash
export LD_LIBRARY_PATH=/work/build-socket-rdma/src:${LD_LIBRARY_PATH:-}
BIN=/work/build-socket-rdma/examples/daqiri_bench_socket

ip netns exec "$SERVER_NS" env LD_LIBRARY_PATH="$LD_LIBRARY_PATH" \
  "$BIN" /tmp/socket-server.yaml --seconds 11 --mode server &

sleep 1

ip netns exec "$CLIENT_NS" env LD_LIBRARY_PATH="$LD_LIBRARY_PATH" \
  "$BIN" /tmp/socket-client.yaml --seconds 10 --mode client

wait
```

For a four-process run, create four server/client YAML pairs with unique server ports such as `5021`, `5022`, `5023`, and `5024`, and unique client local ports such as `5121`, `5122`, `5123`, and `5124`.

## Run the RDMA RoCE benchmark

Start from the canonical `examples/daqiri_bench_rdma_tx_rx.yaml` for a one-process
smoke test, or generate independent roles for namespace/cross-host runs. The full
canonical config can run both endpoints in one process:

```bash
./build-socket-rdma/examples/daqiri_bench_rdma \
  examples/daqiri_bench_rdma_tx_rx.yaml \
  --seconds 10 --mode both
```

`rdma_bench_server` and `rdma_bench_client` accept `cpu_core` plus optional
`tx_depth`, `rx_depth`, and `batch_size` fields. `cpu_core` pins the benchmark application's
server/client role thread, separately from the DAQIRI queue worker cores. The
depth defaults follow the `ib_send_bw` shape:
`tx_depth: 128`, `rx_depth: 512`. The benchmark preposts receive work before
sending, refills receive work after completions, and keeps the transmit side
bounded by `tx_depth`. For 4 KiB SEND-style stress tests, set the RX/TX
memory-region `num_bufs` high enough for the chosen windows, for example at
least `rx_depth` receive buffers and `tx_depth` transmit buffers per side.

To use caller-driven RDMA polling, set `poll_mode: direct` on the interface's
RX and/or TX queue and remove that queue's `cpu_core`, `batch_size`, and RX
`timeout_us` fields. The role's `batch_size` defaults to one message per submission.
Set it to 32 on the sending role with indirect TX to batch the SENDs. A receive-only
role with direct RX and TX and `--workload none` polls and reposts up to 32 receives
at a time. When both directions are direct, only the benchmark role thread services
data-path work. Small SENDs from `huge` or `host_pinned` memory are inlined
when they fit the QP's returned
inline capacity (128 bytes requested); GPU messages use DMA.

Use [`daqiri_bench_rdma_latency`](perftest.md#control-the-workload) for a paired
direct RC SEND round trip with prepared buffers.

RDMA applications can enable `tx.accurate_send: true` and call
`set_packet_tx_time()` before submitting a SEND to schedule it on supported mlx5
hardware. Both TX polling modes are supported. This requires a PTP-synchronized
real-time NIC clock, RoCE QP real-time timestamp support, and matching wall-clock
RX/TX CQs. The timestamp must be submitted ahead of its deadline and remain strictly
less than four seconds from `CLOCK_REALTIME` at assignment and posting. RC backpressure or retries can delay
the SEND beyond its scheduled time. The benchmark sends immediately unless the
application explicitly assigns timestamps; enabling the option alone does not pace
traffic. See [Accurate Send](../api-reference/configuration.md#accurate-send).

For application round-trip latency, `tests/platform/rdma_latency.cpp` provides a
hardware-only RC SEND ping-pong test. It preallocates registered handles, echoes
from the receive buffer without copying, and validates server payloads after SEND
completion. Build and invocation details are in `tests/platform/README.md`.
Compare identical message sizes, memory kinds, CPU placement, and timing boundaries.
`ib_send_lat` reports half of its measured round trip; double its reported value
when comparing against this test's application RTT.

For namespace testing, split the file by role just as in the Linux socket test:

- The server YAML keeps the server memory regions, the server interface with `socket_config.mode: server`, and `rdma_bench_server`.
- The client YAML keeps the client memory regions, the client interface with `socket_config.mode: client`, and `rdma_bench_client`.
- Both files use `stream_type: "socket"` and `roce://` endpoint URIs.
- The client DAQIRI interface uses its local `roce://` endpoint; `rdma_bench_client.server_address` and `server_port` choose the peer at the app layer.
- `rdma_bench_client.client_address` should be the client namespace IP.

Run the split RDMA test with the same namespace pair:

```bash
export LD_LIBRARY_PATH=/work/build-socket-rdma/src:${LD_LIBRARY_PATH:-}
BIN=/work/build-socket-rdma/examples/daqiri_bench_rdma

ip netns exec "$SERVER_NS" env LD_LIBRARY_PATH="$LD_LIBRARY_PATH" \
  "$BIN" /tmp/rdma-server.yaml --seconds 11 --mode server &

sleep 1

ip netns exec "$CLIENT_NS" env LD_LIBRARY_PATH="$LD_LIBRARY_PATH" \
  "$BIN" /tmp/rdma-client.yaml --seconds 10 --mode client

wait
```

Use `ib_send_bw` or `ib_write_bw` in the same namespaces as a comparison baseline, and monitor `mlnx_perf` or `ethtool -S` on the same directional interfaces.

## Example Spark socket results

One client/server pair between two DGX Sparks over one direct link, measured in
three independent 30 s repetitions. **Every row is loss-free.** TCP self-paces
through flow control, so it runs unthrottled; UDP has no flow control, so each
UDP row is paced at the highest rate that sustained zero loss across all three
reps (App TX is that rate). The phy columns come from `ethtool -S` on each
host, sampled immediately before and after the measured window and subtracted,
so they are whole-run packet totals for the port rather than rates:

| Protocol | Message size | App TX | App RX | Loss | Client `tx_packets_phy` | Server `rx_packets_phy` |
|---|---:|---:|---:|---:|---:|---:|
| TCP | 1000 | 18.28 Gb/s | 18.28 Gb/s | 0.00% | 7,994,650 | 7,994,650 |
| TCP | 8000 | 52.90 Gb/s | 52.90 Gb/s | 0.00% | 22,460,342 | 22,460,342 |
| TCP | 1 MiB | 55.69 Gb/s | 55.69 Gb/s | 0.00% | 23,439,344 | 23,439,344 |
| UDP | 1000 | 4.00 Gb/s | 4.00 Gb/s | 0.00% | 15,045,910 | 15,045,910 |
| UDP | 8000 | 25.00 Gb/s | 25.00 Gb/s | 0.00% | ≈11.74 M | ≈11.74 M |
| UDP | 65507 | 15.00 Gb/s | 15.00 Gb/s | 0.00% | 6,889,553 | 6,889,553 |

The two phy columns agree to sampling precision in every accepted repetition:
the receiving port took in the same traffic that the sending port put out, so
nothing was lost on the wire. Application packet and byte counts, receiver UDP
errors, and NIC receive-buffer counters were also flat for every UDP row.

Above those rates the receiver sets the pace rather than the wire. The 8 KB
single-flow result reaches 25 Gb/s only with the receive-I/O and application
worker pinned within one performance cluster. Ladder `--target-gbps` to find the
equivalent point after changing message size, host setup, or thread placement.

!!! note "UDP receive-thread placement"
    `rx.queues[].cpu_core` pins the socket receive-I/O thread, while
    `socket_bench_server.cpu_core` and `socket_bench_client.cpu_core` pin the
    separate benchmark workers. Keep each receive-I/O/worker pair in one
    performance cluster and use different CPUs unless intentional sharing is
    part of the measurement.

UDP 1 MiB is intentionally skipped because Linux UDP payloads above `65507` bytes require fragmentation or segmentation behavior outside the benchmark's supported payload model. The 65507 B row does fragment (8 frames per datagram at MTU 9000, visible in its phy count) and reassembly is all-or-nothing, which is why its loss-free rate is lower than the single-frame 8000 B row: past ~15 Gb/s it collapses rather than degrading (58.8% loss at 20 Gb/s, 99.5% unpaced).

## Restore host networking

After tests, move interfaces back to the host and restore the usual IPs. Adjust names and addresses for the target machine:

```bash
for ns in "$CLIENT_NS" "$SERVER_NS"; do
  ip netns exec "$ns" ip link set "$CLIENT_IF" netns 1 >/dev/null 2>&1 || true
  ip netns exec "$ns" ip link set "$SERVER_IF" netns 1 >/dev/null 2>&1 || true
done

ip netns delete "$CLIENT_NS" >/dev/null 2>&1 || true
ip netns delete "$SERVER_NS" >/dev/null 2>&1 || true

for ifc in enp1s0f0np0 enp1s0f1np1 enP2p1s0f0np0 enP2p1s0f1np1; do
  ip addr flush dev "$ifc" >/dev/null 2>&1 || true
  ip link set dev "$ifc" mtu 9082 up >/dev/null 2>&1 || true
done
```

## Loopback disable knobs

If namespace isolation still increments only vport counters, check whether the platform exposes loopback control:

```bash
ethtool --show-priv-flags <interface>
ethtool --set-priv-flags <interface> local_lb off

mlxconfig -d <device> q | grep FORCE_LOOPBACK_DISABLE
mlxconfig -d <device> set FORCE_LOOPBACK_DISABLE=1
```

Treat firmware settings as maintenance-window changes: query first, set only with the proper Mellanox tooling available, then reset or reboot as required and rerun the same `rx_packets_phy` proof.

## RDMA READ/WRITE example

`daqiri_example_rdma_read_write` is a CPU-buffer correctness example for RC
connections. It shares SEND/RECEIVE control messages with the regular RDMA API:

1. The server reserves an exported target slot, posts a notification RECEIVE,
   and SENDs its address, length, rkey, and access mask in an explicit wire format.
2. The client WRITEs 64 bytes to offset 0 and READs them back to verify the data.
3. The client WRITEs another 64 bytes to offset 64 using `RDMA_WRITE_IMM` with
   immediate value 64. The server checks the offset, transferred length, both
   payloads, and that the unrelated RECEIVE buffer was unchanged.
4. The server SENDs an acknowledgment before releasing the exported target.
   Both roles consume their completions and return their buffers.

Build the executable alongside the benchmarks:

```bash
cmake --build build-socket-rdma --target daqiri_example_rdma_read_write -j
```

Copy `examples/daqiri_example_rdma_read_write.yaml` and replace the two IP
placeholders with addresses on your RDMA-capable netdevs, and the master CPU
placeholder with an allowed CPU ID. Both processes read the same configuration;
`--mode` selects their interface before initialization. Start the server first,
then the client on its host:

```bash
# Server host
./build-socket-rdma/examples/daqiri_example_rdma_read_write /tmp/rdma-rw.yaml --mode server
# Client host
./build-socket-rdma/examples/daqiri_example_rdma_read_write /tmp/rdma-rw.yaml --mode client
```

Leave `DAQIRI_RDMA_SEND_SIGNAL_EVERY` unset or set to `1`: control SENDs need
individual completions. Each role must print `PASS` and exit zero.
The example has a 20-second connection
and completion timeout. It demonstrates correctness, not throughput. Direct
polling is the template default. To exercise indirect or mixed polling, change
RX and/or TX `poll_mode` to `indirect` and add `cpu_core` plus `batch_size: 1` to
each indirect queue. Keep direct queues free of those worker-only fields.

The 32-bit immediate value is an application convention, not an automatic remote
address. Ordinary WRITE and READ only produce local completions. WRITE_IMM
requires a posted peer RECEIVE for each notification; the receiver reads the
actual payload from its reserved exported memory, not the RECEIVE buffer.
See the [C++ API](../api-reference/cpp.md#explicit-write-with-immediate-notifications) for
notification metadata and ownership rules.
