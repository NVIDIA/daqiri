---
hide:
  - navigation
---

# Socket and RDMA Benchmarking

Use [DAQIRI perftest](perftest.md) for TCP, UDP, and RoCE bandwidth and
latency. TCP and UDP use Linux sockets. RoCE uses RDMA verbs and requires
the `ibverbs` engine. A two-host RoCE run also needs IP reachability between
the endpoints. For DGX Spark, see the
[cross-host network setup](../tutorials/system_configuration.md#cross-host-variant-two-sparks).

## Protocol choices

| Perftest transport | DAQIRI configuration | Data path |
|---|---|---|
| `--transport tcp` | `stream_type: "socket"` with `tcp://` endpoints | Linux byte stream |
| `--transport udp` | `stream_type: "socket"` with `udp://` endpoints | Linux datagrams up to 65,507 payload bytes |
| `--transport roce` | `stream_type: "socket"` with `roce://` endpoints | RDMA RC SEND |

## Build and launch a test shell

[Build perftest](perftest.md#build-perftest) on both peers. Select
`-DDAQIRI_ENGINE=""` for TCP and UDP alone or `-DDAQIRI_ENGINE=ibverbs` to
include RoCE. For loopback smoke tests, run directly on the build host.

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

Use IPv4 loopback for a local smoke test. Run both bandwidth and latency
for TCP and UDP:

```bash
for transport in tcp udp; do
  daqiri_perftest bw --transport "$transport" --topology same-host \
    --client-address 127.0.0.1 --server-address 127.0.0.1 --message-size 1024
  daqiri_perftest lat --transport "$transport" --topology same-host \
    --client-address 127.0.0.1 --server-address 127.0.0.1 --message-size 64
done
```

### Receive backpressure and queue sizing

The smallest `num_bufs` in a receive queue's referenced memory regions bounds
its application packet backlog. TCP stops reading when the queue fills, so
backpressure reaches the sender. UDP stops draining the socket when the queue
fills, so the kernel drops overflow datagrams once its receive buffer fills.
Use `--rx-mr` to vary the queue's backing storage. Check TCP retransmissions
and UDP receive buffer errors along with the application counts.

### Run paired socket or RoCE tests in namespaces

Use the namespace and address variables from the previous sections. Set
`TRANSPORT` to `tcp`, `udp`, or `roce`. Start the server first and run
the client with the same settings. Repeat with `lat` for latency.

```bash
BIN=$(command -v daqiri_perftest)
TRANSPORT=tcp
TEST=bw
SIZE=1024
args=("$TEST" --transport "$TRANSPORT" --topology same-host
      --client-address "$CLIENT_IP" --server-address "$SERVER_IP"
      --message-size "$SIZE")

ip netns exec "$SERVER_NS" "$BIN" "${args[@]}" --role server \
  --interface "$SERVER_IF" --json /tmp/daqiri-server.json &
server_pid=$!
ip netns exec "$CLIENT_NS" "$BIN" "${args[@]}" --role client \
  --interface "$CLIENT_IF" --json /tmp/daqiri-client.json
wait "$server_pid"
```

For two machines, use `--topology two-host` and run each role directly on its
host with its local interface. The default control endpoint is the server
address on TCP port 18500. Use `--queues` for concurrent lanes and
`--bidirectional` for simultaneous bandwidth in both directions.

## Run the RDMA RoCE benchmark

Set `TRANSPORT=roce` in the [paired example](#run-paired-socket-or-roce-tests-in-namespaces)
and use RDMA-capable interfaces. Perftest defaults to direct TX and RX
polling for latency. Use `--tx-poll`, `--rx-poll`, `--tx-depth`,
`--rx-depth`, and `--batch-size` to control polling, outstanding work,
and indirect bursts. See [perftest workload controls](perftest.md#control-the-workload)
for defaults and buffer sizing.

Use `ib_send_bw` or `ib_send_lat` with equivalent message sizes, memory
kinds, and CPU placement for a verbs comparison. Compare matching
measurement intervals. In paired round-trip tests, double the
half-round-trip values reported by `ib_send_lat` when comparing with the
perftest RTT.

For application code, see the [Linux socket example](https://github.com/NVIDIA/daqiri/blob/main/examples/socket_bench.cpp),
[RDMA SEND example](https://github.com/NVIDIA/daqiri/blob/main/examples/rdma_bench.cpp),
and [RDMA ping-pong example](https://github.com/NVIDIA/daqiri/blob/main/examples/rdma_latency_bench.cpp).
See [Accurate Send](../api-reference/configuration.md#accurate-send) for
scheduled RDMA SENDs in applications.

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

To run the separate API correctness example, build its target:

```bash
cmake --build build-perftest --target daqiri_example_rdma_read_write -j
```

Copy `examples/daqiri_example_rdma_read_write.yaml` and replace the two IP
placeholders with addresses on your RDMA-capable netdevs, and the master CPU
placeholder with an allowed CPU ID. Both processes read the same configuration;
`--mode` selects their interface before initialization. Start the server first,
then the client on its host:

```bash
# Server host
./build-perftest/examples/daqiri_example_rdma_read_write /tmp/rdma-rw.yaml --mode server
# Client host
./build-perftest/examples/daqiri_example_rdma_read_write /tmp/rdma-rw.yaml --mode client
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
