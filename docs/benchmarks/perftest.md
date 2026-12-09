# DAQIRI perftest

Use `daqiri_perftest` to compare bandwidth and latency with a consistent command line across raw Ethernet, RoCE, TCP, and UDP. Build with `DAQIRI_BUILD_EXAMPLES=ON` to get the launcher in the build root or the installed `bin` directory. The launcher uses Python 3 and PyYAML and works with `DAQIRI_BUILD_PYTHON=OFF`.

## Select the path

| Topology | Arguments and path |
| --- | --- |
| `hw-loopback` | Raw ibverbs with `--interface <netdev>`. The NIC returns packets internally on the selected port. |
| `sw-loopback` | Raw DPDK, one queue pair and no interface argument. DAQIRI returns packets in software. |
| `same-host --role local` | For raw Ethernet, provide two cabled interfaces with `--client-interface` and `--server-interface`. Raw ibverbs bandwidth also accepts up to two `--interface-pair` options. For IP transports, provide both IPv4 addresses and optionally the two netdevs to verify address assignment. |
| `same-host` or `two-host` with paired roles | Run once per peer. For raw Ethernet, specify each local `--interface`, the other side’s `--peer-mac`, and the server’s TCP `--control IP:PORT`. For IP transports, specify both IPv4 addresses on each side. Optionally specify the local `--interface` to check address assignment. |

Raw interface arguments accept a netdev or PCI BDF. Use a netdev name when several netdevs map to the same BDF. Paired IP tests use the server address and TCP port 18500 for control by default. Start the server first, then the client with matching test settings. Run each command in its existing network namespace when applicable. Linux can route two local IPs through its local path. Use the directional physical-port counters to confirm a cabled path.

This command measures application latency over local TCP for two queue pairs and two message sizes. Append `--dry-run` to print the resolved YAML and validate it without traffic.

```bash
daqiri_perftest lat --transport tcp --topology same-host \
  --client-address 127.0.0.1 --server-address 127.0.0.1 \
  --queues 2 --sizes 64,4096 --bidirectional \
  --json tcp-latency.json --samples-csv tcp-probes.csv
```

On a host with a usable mlx5 NIC, select its netdev for an internal hardware-loopback bandwidth test.

```bash
sudo daqiri_perftest bw --transport raw --engine ibverbs --topology hw-loopback \
  --interface eth1 --queues 2 --sizes 64,1024,4096 --json ibverbs-bw.json
```

### Same-host raw ibverbs bandwidth across both Spark PCIe links

Cable the two physical ports together and use one `--interface-pair CLIENT,SERVER`
per logical interface pair. Supply every endpoint with this option. The
endpoints must resolve to distinct netdevs and PCI BDFs. Each pair gets `--queues` queues
per active direction. Traffic flows from client to server by default.
`--bidirectional` adds simultaneous server-to-client traffic on every pair.
All lanes share one measurement window per size. Each pair and size case has
its own UDP steering range starting from `--server-port`.

```bash
daqiri_perftest bw --transport raw --engine ibverbs --topology same-host \
  --interface-pair enp1s0f0np0,enP2p1s0f1np1 \
  --interface-pair enP2p1s0f0np0,enp1s0f1np1 \
  --bidirectional --queues 2 --packet-size 8192 --batch-size 256 \
  --seconds 25 --json spark-four-interfaces.json
```

Explicit `--app-cores`, `--tx-cores`, and `--rx-cores` lists follow the order
of the pair options. Within each pair, list the server's queues in ascending
order, then the client's. With two pairs and two queues, supply one CPU value
or eight values per list. For one-way traffic, the lists still have one entry
per lane. The TX and RX pollers use only the entries for their active lanes.

The launcher groups physical counters by the kernel's `phys_switch_id` and
`phys_port_name`. When those identifiers are unavailable or ambiguous for the
test setup, pass one `--physical-port-group INTERFACE[,INTERFACE...]` per
physical port. Include each test interface exactly once. For the Spark example,
the explicit groups would be `--physical-port-group enp1s0f0np0,enP2p1s0f0np0`
and `--physical-port-group enp1s0f1np1,enP2p1s0f1np1`.

## Control the workload

- `--packet-size` and comma-separated `--packet-sizes` select raw Ethernet L2 frame bytes excluding FCS. `--message-size` and `--message-sizes` select application message bytes. Use one size selector per run. The original `--size` and `--sizes` keep their transport-dependent units.
- `--queues` assigns one steering flow per raw queue, one RC connection per RoCE queue pair, or one endpoint per TCP/UDP queue pair. Socket ports increment for each queue and each sweep size.
- `--pacing-gbps N` requests a whole Gbps cap per active TX queue for raw ibverbs bandwidth; omission or `0` is unpaced. Paired roles must request the same rate. The console and JSON `settings.requested_pacing_gbps` report the requested rate separately from achieved throughput. Hardware support and limits follow the [TX queue pacing reference](../api-reference/configuration.md#transmit-configuration-tx).
- Repeat `--tx-mr` and `--rx-mr` as `kind:buffer_bytes:buffer_count[:affinity]` to define ordered raw packet segments or a single socket/RoCE region. Each queue has its own region configuration. For TCP/UDP, the region sizes limit payload capacity and RX backlog. Default storage is huge for DPDK, host-pinned for ibverbs/RoCE, and host for TCP/UDP.
  Raw ibverbs defaults to RX buffers of at least 1,024 bytes for striding queue compatibility. The largest frame in a sweep can increase this size. `--rx-mr` overrides the default, and the selected packet or message size controls the bytes sent.
- Raw ibverbs and RoCE latency default to direct TX and RX polling, which submits one packet or operation at a time. Raw bandwidth, DPDK, TCP, and UDP default to indirect polling. Override either direction with `--tx-poll` or `--rx-poll`. Use `--batch-size` for indirect bursts and `--tx-cores` or `--rx-cores` for indirect pollers. Set `--master-core` and `--app-cores` for application placement. A local run lists server queues before client queues. A single CPU value applies to all queues. For bidirectional TCP bandwidth, `--rx-app-cores` controls the application reader threads.
- Automatic placement uses allowed isolated CPUs for application and polling threads first and prefers an ordinary CPU for the master. Perftest warns if it finds too few isolated CPUs for the requested layout or none at all. Explicit CPU options take precedence. Paired processes on the same host warn if their benchmark CPU assignments overlap.
- In latency mode, `--realtime-priority 80` runs the application threads with `SCHED_FIFO` and verifies the requested priority before starting probes. It requires `CAP_SYS_NICE` or a sufficient `RLIMIT_RTPRIO`. With direct polling these threads also poll the hardware queues.
- Bandwidth defaults to 2 seconds of warmup and 10 seconds of measurement. Use `--warmup-seconds` and `--seconds` to change them. Latency defaults to 1,000 warmup probes and 10,000 measured probes per queue and direction. Use `--warmup-samples` and `--samples` to change them.
- RoCE bandwidth defaults to up to 1,024 posted receives per connection. The RX region's buffer count and the burst metadata shared by local queues cap the target. `--rx-depth` overrides the default within those limits. Paired receive-only RoCE bandwidth servers default to direct polling and replenish released RX buffers in batches of up to 32. RoCE latency defaults to one posted receive per connection and also accepts `--rx-depth`.
- Indirect RoCE bandwidth submits each RC SEND burst in one verbs call. Providers with atomic posting generate one successful completion per burst. For a receive-only peer, `--rx-poll direct --tx-poll direct` runs both sides of the receiver's queue pair on its application thread. The sender can still use indirect polling to submit batches.
- `--bidirectional` starts simultaneous bandwidth streams. Latency runs one probe at a time, with a separate phase for each initiator and queue.

TCP and RoCE accept message sizes above 64 KiB, up to 2,147,483,647 bytes
subject to available memory and RoCE adapter limits. UDP payloads are limited
to 65,507 bytes. This example sweeps TCP message sizes from 64 KiB to 8 MiB.

```bash
daqiri_perftest bw --transport tcp --topology same-host \
  --client-address 127.0.0.1 --server-address 127.0.0.1 \
  --message-sizes 65536,1048576,8388608
```

Perftest sizes the default memory regions for the largest message in the sweep.
For RoCE, it uses a nominal 256 MiB per generated region to scale the default
buffer counts, queue depths, and indirect batch size. An 8 MiB maximum gives
32 buffers per default region. Explicit batch sizes, depths, or memory regions
can increase memory use. Each generated region has room for at least one
message and covers its configured depth and batch size.

For an example-to-CLI RoCE bandwidth comparison, use `daqiri_bench_rdma
--workload none`. Set `batch_size` in the sender's `rdma_bench_client` or
`rdma_bench_server` section and use an indirect TX queue. A receive-only role
can use direct RX and TX queues for bulk receive recycling.

`daqiri_bench_rdma_latency CONFIG server|client WARMUP SAMPLES CSV` uses
the same preallocated direct RC ping-pong loop as the CLI's unidirectional
software RTT mode. The CLI uses this loop when both peers select direct RX
and TX polling. A pair with mixed polling modes uses the per-probe control
exchange. Run the same perftest build on both peers for RoCE latency.

For the standalone example, give each role a separate YAML with direct RX and TX and set
`message_size`, `cpu_core`, and `rx_depth` in its `rdma_bench_<role>`
section. Use the bandwidth example's `DATA_TX_GPU_<ROLE>` and
`DATA_RX_GPU_<ROLE>` memory region names. Both roles must use the same
warmup and sample counts. Set `opaque_payload: true` on both roles when using device regions and
`zero_init: true` on their device TX regions. The client writes the CSV.

In raw message mode each message is one UDP payload. The application bandwidth
report counts payload bytes, and JSON includes the frame size before Ethernet
padding. For ibverbs, perftest announces the named sender and places only the
payload in TX regions. RX regions and DPDK TX regions hold the payload plus the
42-byte Ethernet/IPv4/UDP header and any Ethernet padding. Use a message size
that fits the path MTU.

DAQIRI zeroes device TX regions during setup. For raw ibverbs packet-size
bandwidth runs with indirect TX and a batch larger than one, a single device
region sized for the largest complete frame is initialized with its Ethernet,
IPv4, and UDP header before traffic. On supported mlx5 devices, these bursts
use enhanced multi-packet send (eMPW), the same TX path as the raw bandwidth
sample. Perftest prints the selected frame layout. The named sender supplies
the header for device layouts that only have room for the payload, and for
device-header layouts in direct, single-packet, or latency runs. Raw DPDK
requires the first 42 TX bytes to be CPU-accessible.

```bash
sudo daqiri_perftest lat --transport raw --engine ibverbs --topology hw-loopback \
  --interface eth1 --message-size 1024
```

## Interpret the result

Before traffic, the launcher prints warning and error findings from the read-only `tune_system.py` checks on both peers. Tuning findings are advisory. Use `--json` to retain resolved settings and results, and `--samples-csv` to retain individual latency probes.

The console shows the run and queue configuration above the results tables. Latency
uses microseconds and labels software and hardware intervals. Bandwidth reports
application rates and counts in one table and available NIC counter rates in another.
The JSON and probe CSV retain their original units and precision.

Bandwidth displays submission and reception per direction and queue, with receive drain traffic reported separately. On supported NICs, the launcher samples `mlnx_perf` once per second and keeps complete intervals inside the measurement window. Hardware loopback reports the aggregate `vport_loopback_bytes` rate once. Cabled runs check the sender TX and receiver RX physical counters.

In interface-pair mode, bandwidth rows identify the pair, logical netdev, and
queue. For each pair and direction, compare submitted frames with received
frames plus receive drain. The NIC report uses one sampling interface per
physical port and lists its member netdevs. The aggregate wire TX and RX rates
in `wire_bandwidth` sum the corresponding per-port medians. A direction is
unavailable if any physical port lacks samples for it. JSON retains the
measurement window and the per-port sample arrays.

Same-host software latency starts immediately before TX submission and ends when the application receives the matching packet or complete TCP message. Where available, hardware latency on the same probe is RX hardware timestamp minus TX CQE timestamp. A TX completion can follow RX, so the difference is signed. Both distributions include min, median, p95, p99, and max. Two-host measurements use full application ping-pong RTT. Paired same-host runs also use RTT for the software interval if the CPU clock domains cannot be verified.

For a raw ibverbs echo with two processes, pass `--hardware-rtt` on both roles with `--topology same-host` or `--topology two-host`. The initiator reports `reply_rx_hw_minus_request_tx_cqe` alongside `application_rtt` for the same probes. The hardware interval uses the initiator's NIC clock for both timestamps and includes the responder's application turnaround. With direct polling, the responder prepares each reply before signaling readiness. Host-only runs validate the payload token after posting the reply. Device-memory runs use the dedicated receive queue, frame or message length, and raw flow ID where available to match one probe at a time. A timeout invalidates an opaque-payload case so a late reply cannot be counted toward a later probe. With `--bidirectional`, each role initiates its own phase.

Check the active `REAL_TIME_CLOCK_ENABLE` values and PTP clock alignment for hardware comparison. Raw ibverbs and RoCE hardware latency use the same packed wall-clock CQE format for TX and RX. Perftest submits the TX packets immediately. For distinct PHCs, observed clock skew plus sampling uncertainty must be at most 1 µs before and after the case. Perftest prefers Linux kernel cross-timestamps and records the sampling method in the JSON preflight. If the settings, clock comparison, or timestamp APIs prevent hardware measurement, the launcher reports the reason and uses CPU timing. The CPU result includes application TX and RX processing. See the [firmware and PTP setup guide](../tutorials/system_configuration.md#enable-accurate-tx-scheduling-packet-pacing-and-hardware-rx-timestamps).

Agent run instructions are in [examples/perftest/AGENTS.md](https://github.com/nvidia/daqiri/blob/main/examples/perftest/AGENTS.md). Potential comparative tests include CQ completion moderation, RDMA READ/WRITE, and latency while running an independent bandwidth load.
