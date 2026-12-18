---
title: TCP with GPUDirect
description: Configure DAQIRI's Linux TCP socket engine for GPUDirect RX and TX, size GPU buffers, and tune ConnectX offloads.
---

# TCP with GPUDirect

Select `kind: device` on a TCP socket queue to receive into or transmit from
CUDA memory. DAQIRI allocates and exports the GPU memory as a DMA-BUF and
configures the Linux socket. Your application uses the DAQIRI burst API.
The NIC moves payload bytes directly between the network and GPU memory while
the Linux TCP stack handles headers, acknowledgments, and stream ordering.
Each direction can use GPU or host memory independently, including with a peer
that uses ordinary TCP sockets. See [Linux Device Memory TCP](https://docs.kernel.org/networking/devmem.html).

## Requirements

| Direction | Minimum kernel checked by DAQIRI | Required capabilities |
|---|---|---|
| GPU RX | Linux 6.12 | Device Memory TCP RX, ConnectX `mlx5_core` with TCP header/data split and flow steering, `CAP_NET_ADMIN` for queue binding |
| GPU TX | Linux 6.16 | Device Memory TCP TX binding, ConnectX `mlx5_core` with netmem TX, scatter-gather and TX checksum offload |

Verify that the running kernel includes `CONFIG_NET_DEVMEM` and that its
mlx5 driver and NIC firmware support the required features. Upstream Linux
enables `CONFIG_NET_DEVMEM` when DMA-BUF and page-pool support are present.
Use a CUDA GPU and driver that support exporting device allocations as
DMA-BUFs, and choose a GPU local to the NIC. The measurements below used
ConnectX-9 with Linux `7.0.0-2024-nvidia-bos-64k`.
[Linux kernel networking configuration](https://github.com/torvalds/linux/blob/v7.0/net/Kconfig#L64-L68)

## Prepare the Linux interfaces

This example uses IPv4 with MTU 1500. Configure the sender interface with
`192.0.2.10` and the receiver interface with `192.0.2.11`, and verify the route
over the test link. Substitute your actual netdevs and addresses. Apply the
commands on their respective hosts or network namespaces with network admin
privileges. Record the original settings so you can restore them after testing.

On the sending netdev, enable checksum offload, scatter-gather, TCP segmentation
offload (TSO), and generic segmentation offload (GSO).

```bash
TX_NETDEV=eth1
sudo ethtool -K "$TX_NETDEV" tx on sg on tso on gso on
ethtool -k "$TX_NETDEV"
```

On the receiving netdev, enable RX checksum offload, software GRO, ConnectX
hardware GRO, n-tuple filters, and TCP header/data split. The example reserves
hardware RX queue 7 for this flow. It assumes the interface has at least eight
RX queues and that queue 7 and rule location 31 are available. The RSS command
distributes default traffic across queues 0 through 6. The n-tuple rule sends
only the specified TCP flow to the DMA-BUF-backed queue.

```bash
RX_NETDEV=eth1
sudo ethtool -K "$RX_NETDEV" rx on gro on rx-gro-hw on ntuple on
sudo ethtool -G "$RX_NETDEV" tcp-data-split on
sudo ethtool -X "$RX_NETDEV" equal 7
sudo ethtool -N "$RX_NETDEV" flow-type tcp4 \
  src-ip 192.0.2.10 src-port 5200 dst-ip 192.0.2.11 dst-port 5201 \
  action 7 loc 31
ethtool -k "$RX_NETDEV"
ethtool -g "$RX_NETDEV"
ethtool -x "$RX_NETDEV"
ethtool -n "$RX_NETDEV"
```

Install the rule before opening the connection. The client must bind source
port `5200` to match it. Verify default RSS and any existing steering rules
keep unrelated traffic off queue 7. DAQIRI reports host-backed TCP payloads on
the device RX path as errors. After stopping the receiver, remove the example
filter with `sudo ethtool -N "$RX_NETDEV" delete 31` and restore the saved
settings.

## Configure DAQIRI

Start the receiving application with this YAML. The interface `address` is the
ConnectX netdev name. The RX `id` matches the hardware queue in the flow rule.
`affinity` selects the CUDA device by ordinal. TCP device RX uses indirect
polling with a DAQIRI RX worker.

```yaml
daqiri:
  cfg:
    version: 1
    stream_type: socket
    engine: socket
    master_core: -1
    memory_regions:
      - {name: GPU_RX, kind: device, affinity: 0, num_bufs: 2048, buf_size: 65536}
    interfaces:
      - name: receiver
        address: eth1
        socket_config:
          mode: server
          local_addr: tcp://192.0.2.11:5201
        rx:
          queues:
            - {name: RX, id: 7, cpu_core: -1, batch_size: 1, memory_regions: [GPU_RX]}
```

Start the sending application with this YAML. TX queue `id` is the DAQIRI
queue ID used to submit a burst. Linux and the driver select the physical TX
queue.

```yaml
daqiri:
  cfg:
    version: 1
    stream_type: socket
    engine: socket
    master_core: -1
    memory_regions:
      - {name: GPU_TX, kind: device, affinity: 0, num_bufs: 256, buf_size: 65536}
    interfaces:
      - name: sender
        address: eth1
        socket_config:
          mode: client
          local_addr: tcp://192.0.2.10:5200
          remote_addr: tcp://192.0.2.11:5201
        tx:
          queues:
            - {name: TX, id: 0, cpu_core: -1, batch_size: 32, memory_regions: [GPU_TX]}
```

Each device queue references a single DAQIRI-owned memory region. Use
`daqiri_init_from_yaml_file()` with the corresponding file. Applications that
choose addresses and ports at runtime can use a deferred TCP endpoint and
DAQIRI's `socket_listen_tcp()`, `socket_accept_tcp()`, and `socket_connect_tcp()`
APIs. Use the same fixed source and destination tuple for steering.
[Socket configuration reference](../api-reference/configuration.md#socket-and-rdma-endpoint-configuration)

### Receive and transmit with bursts

- **Receive.** Poll `get_rx_burst(&burst, 0, 7)` for the first port's queue 7.
  Retry on `Status::NULL_PTR`, stop on `Status::END_OF_STREAM`, and handle
  errors. On success, iterate over `get_num_packets(burst)`.
  Each `get_packet_ptr(burst, i)` is a
  CUDA device pointer to `get_packet_length(burst, i)` contiguous stream bytes.
  Pass it to CUDA work. Call `free_all_packets_and_burst_rx()` after that work
  completes, for example after a CUDA event recorded after its last use.
- **Transmit.** Call `create_tx_burst_params()`, then
  `set_header(burst, 0, 0, count, 1)` and `get_tx_packet_burst(burst)` to allocate
  `count` entries. For the configured client above, use connection ID `0`.
  For a runtime connection, pass its returned ID to `set_connection_id()`.
  Write payloads into the GPU pointers from `get_packet_ptr()`, and call
  `set_packet_lengths(burst, i, {length})` for each entry. Wait for the producing
  CUDA work to finish before `send_tx_burst()`. Sending consumes the burst and
  DAQIRI waits for Linux zero-copy completions before recycling its slots. Free
  a burst you abandon before submission with `free_all_packets_and_burst_tx()`.

The TCP device-memory test shows the full C++ call sequence and verifies the
payload sent from GPU TX and received into GPU RX. [Test source](https://github.com/NVIDIA/daqiri/blob/c67c10015c843039b15687b0bfb9d559fceef9ae/tests/platform/tcp_devmem_api_test.cpp)
and [run instructions](https://github.com/NVIDIA/daqiri/tree/c67c10015c843039b15687b0bfb9d559fceef9ae/tests/platform#tcp-device-memory-transmit-through-the-daqiri-api).
See the [C++ API guide](../api-reference/cpp.md) for status and ownership
conventions.

## Size the GPU memory regions

### RX pool and stream framing

DAQIRI allocates one DMA-BUF pool per device RX queue, with `buf_size * num_bufs`
bytes rounded up to the host page size. Linux and the driver choose the DMA
offsets and fragment lengths inside that pool. `buf_size` contributes to the
pool size. `num_bufs` also limits how many received chunks can wait in the
DAQIRI queue for the application to dequeue. The NIC RX ring has its own depth.
GPU processing that retains a dequeued burst still holds DMA-BUF space until
the burst is released.

Start with `buf_size: 65536` and `num_bufs: 2048` for a 128 MiB pool per RX
queue. Budget for the NIC's posted buffers, bytes in flight in the receive path,
and bytes the application retains. At 150 Gb/s, holding 1 ms of payload takes
about 18.75 MB before driver and burst headroom. Check RX out-of-buffer and
work-queue errors under sustained load and adjust the pool and application
retention together. On a 64 KiB-page host, `buf_size: 1500` with
`num_bufs: 89478` also rounds to 128 MiB, with a much larger DAQIRI queue limit.
Either configuration can return a contiguous fragment larger than 1500 bytes.

TCP delivers an ordered byte stream. Keep a byte offset per connection and
supply message boundaries with a fixed size or a length prefix. With MTU 1500,
the NIC may place payloads from several segments adjacently and return a larger
GPU fragment. Other segments may land at different offsets in the same pool.
Use each pointer and length independently. A 10 MB message can arrive in many
chunks regardless of the configured `buf_size` or GRO limit. If the next GPU
operation requires a single 10 MB span, gather the chunks into an
application-owned GPU buffer by stream offset and release each burst after the
gather finishes. Streaming consumers can release fragments as they go, so a
message may exceed the pool capacity.

### TX slots and burst size

For TX, `buf_size` is the capacity of one allocated GPU slot. `num_bufs` is
the number of slots the queue can hold across allocated and submitted bursts.
Set it to cover the largest burst plus any additional bursts the producer keeps
allocated. Set `batch_size` to the default number of entries per burst, or set
the actual count in the burst header. A payload larger than one slot must be
split across entries or use a larger slot. TCP and TSO segment the stream to
the path MTU.

For one 10 MB (10,000,000-byte) message with MTU 1500, choose the TX layout that
matches the GPU producer.

| GPU producer | `buf_size` | `num_bufs` | Submit |
|---|---:|---:|---|
| Produces one contiguous message at a time | 10000000 | 1 | One entry with length 10000000 |
| Produces chunks and keeps a whole message available | 65536 | 153 or more | 152 full entries and a final 38528-byte entry |

The 256-entry TX pool in the example also fits the 153-entry message. You can
submit the chunks over several smaller bursts and recycle slots, since TCP
preserves byte order across submissions. For 10 MiB (10,485,760 bytes), use
160 full 64 KiB entries. Measure several burst sizes for sustained throughput.
Larger bursts can keep more bytes in flight before DAQIRI waits for completion,
at the cost of more GPU memory and potentially higher latency.

## Tune sustained throughput

### Enable IPv4 BIG TCP

The sender can pass larger GSO units to the NIC for segmentation, and the
receiver can process larger software GRO aggregates in the TCP stack. The MTU
still determines the size of the packets on the link. The default software
limit is 65,536 bytes. Linux permits up to 524,280 bytes for software GRO, and
the TX setting is also limited by the netdev's advertised `tso_max_size`.
Use `iproute2` with IPv4 BIG TCP support. If the sender advertises a smaller
limit, set `gso_ipv4_max_size` within that limit. Verify the active values.
[ip-link options](https://man7.org/linux/man-pages/man8/ip-link.8.html)
and [Linux GRO limits](https://github.com/torvalds/linux/blob/v7.0/include/linux/netdevice.h#L2251-L2255).

```bash
# Sender
ip -d link show dev "$TX_NETDEV"
sudo ip link set dev "$TX_NETDEV" gso_ipv4_max_size 524280
ip -d link show dev "$TX_NETDEV"

# Receiver
sudo ip link set dev "$RX_NETDEV" gro_ipv4_max_size 524280
ip -d link show dev "$RX_NETDEV"
```

Keep hardware GRO and header split on. Hardware GRO can coalesce eligible
segments during RX. Software GRO can then combine compatible data for TCP
processing by referencing several DMA fragments. The 524,280-byte setting caps
the size of a software aggregate. It gives no guarantee about aggregate size,
DMA placement, or the length of a DAQIRI GPU chunk.
[Linux GRO implementation](https://github.com/torvalds/linux/blob/v7.0/net/core/gro.c).

### Pin workers and verify the data path

1. Use `nvidia-smi topo -m` and NIC NUMA locality to select the CUDA GPU and CPU
   cores. Set RX `cpu_core` to a nearby core and place the application consumer
   and sender on their own nearby cores. Check NIC IRQ placement and CPU use to
   distinguish application, DAQIRI worker, and kernel networking costs.
2. Start with one TCP flow and hardware RX queue. If the link still has
   headroom, configure a DAQIRI endpoint per flow, with a distinct TCP tuple,
   hardware RX queue, DMA-BUF region, and RX worker. Steer each flow to its
   queue. RSS keeps a single flow on one queue.
3. Compare delivered payload bytes per second with the same MTU, topology,
   offloads, flow count, and CPU placement. Use `ss -tin` to check the TCP
   connection and retransmits. Compare `ethtool -S` snapshots for the PHY TX/RX
   byte counters, the intended `rx7_bytes` counter, and RX buffer or work-queue
   errors. Host-memory results measure delivery to CPU memory. Account for any
   subsequent host-to-GPU copies separately if the workload consumes GPU data.

On an uncabled system, use ConnectX PHY local loopback if the port supports it.
The [TCP PHY-loopback scaling harness](https://github.com/NVIDIA/daqiri/tree/c67c10015c843039b15687b0bfb9d559fceef9ae/tests/platform/tcp_devmem_scale)
configures routing, flow steering, and CPU affinity for a host-memory sender
and a DAQIRI receiver. It verifies PHY and queue counters and compares delivery
into host and GPU memory. The same counter checks also apply to a cabled test.

### Measured BIG TCP example

These results used one 400 GbE ConnectX-9 port in PHY local loopback with MTU
1500, one CPU-memory sender, and one GPUDirect RX flow on hardware queue 7.
The sender, DAQIRI RX worker, and consuming application used separate pinned
cores. Each rate is the mean steady-state payload bandwidth of two 256 GiB
runs. Separate tracing runs measured the largest TCP input aggregate and the
largest chunk exposed to the GPU application.

| RX `gro_ipv4_max_size` (B) | TX `gso_ipv4_max_size` (B) | Payload rate (Gb/s) | Largest TCP input aggregate (B) | Largest contiguous GPU chunk (B) |
|---:|---:|---:|---:|---:|
| 65536 | 65536 | 119.9 | 65192 | 65160 |
| 524280 | 65536 | 120.4 | 66640 | 65160 |
| 65536 | 524280 | 135.7 | 65488 | 65160 |
| 524280 | 524280 | 154.5 | 524208 | 65160 |

Enabling both settings increased the measured single-flow rate by 29% while
the largest contiguous GPU chunk stayed at 65,160 bytes.
