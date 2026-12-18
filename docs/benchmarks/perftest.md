# DAQIRI perftest

Use `daqiri_perftest` to compare bandwidth and latency with a consistent command line across raw Ethernet, RoCE, TCP, and UDP. Build with `DAQIRI_BUILD_EXAMPLES=ON` to get the launcher in the build root or the installed `bin` directory. The launcher uses Python 3 and PyYAML and works with `DAQIRI_BUILD_PYTHON=OFF`.

## Select the path

| Topology | Arguments and path |
| --- | --- |
| `hw-loopback` | Raw ibverbs with `--interface <netdev>`. The NIC returns packets internally on the selected port. |
| `sw-loopback` | Raw DPDK, one queue pair and no interface argument. DAQIRI returns packets in software. |
| `same-host --role local` | For bandwidth over TCP, UDP, raw ibverbs, or RoCE, provide up to eight `--interface-pair` options. The single-pair syntax uses `--client-interface` and `--server-interface` for raw Ethernet, or both IPv4 addresses and optionally the netdevs for IP transports. |
| `same-host` or `two-host` with paired roles | Run once per peer. For raw Ethernet, specify each local `--interface`, the other side’s `--peer-mac`, and the server’s TCP `--control IP:PORT`. For IP transports, specify both IPv4 addresses on each side. Optionally specify the local `--interface` to check address assignment. |

Raw interface arguments accept a netdev or PCI BDF. Use a netdev name when several netdevs map to the same BDF. Paired IP tests use the server address and TCP port 18500 for control by default. Start the server first, then the client with matching test settings. Run each command in its existing network namespace when applicable. Linux can route two local IPs through its local path. Use the directional physical-port counters to confirm a cabled path.

For raw Ethernet wire loopback, check that both cabled ports are up with carrier
and report the same negotiated speed in `ethtool`. Use the two netdev names in
the perftest command. Add `--bidirectional` to transmit and receive on both
ports simultaneously. For each traffic direction, check the transmitting
port's TX PHY counters against the receiving port's RX PHY counters. The
[DGX Spark report](performance-dgx-spark.md#single-host-loopback-benchmarks)
shows a measured setup. Append `--dry-run` to print and validate the generated
YAML without sending traffic. The
[perftest worker](https://github.com/NVIDIA/daqiri/blob/main/examples/perftest/worker.cpp)
runs that configuration. For example application code and YAML, see the
[raw GPUDirect example source](https://github.com/NVIDIA/daqiri/blob/main/examples/raw_gpudirect_bench.cpp)
and [`daqiri_bench_raw_tx_rx.yaml`](https://github.com/NVIDIA/daqiri/blob/main/examples/daqiri_bench_raw_tx_rx.yaml).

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

### Same-host bandwidth with multiple interface pairs

Repeat `--interface-pair FIRST,SECOND` up to eight times. By default the first
endpoint sends and the second receives. With `--bidirectional`, both endpoints
send and receive simultaneously. Each pair gets `--queues` queues per active
direction, and all lanes share one measurement window per size.

For raw ibverbs, use netdev names or PCI BDFs for cabled endpoints. Each
endpoint must resolve to a distinct netdev and PCI BDF. Each pair and size
has its own UDP steering range starting from `--server-port`.

```bash
daqiri_perftest bw --transport raw --engine ibverbs --topology same-host \
  --interface-pair eth1,eth2 --interface-pair eth3,eth4 \
  --bidirectional --queues 2 --packet-size 8192 --batch-size 256 \
  --seconds 25 --json raw-multi-pair.json
```

For TCP, UDP, or RoCE, use a netdev with one IPv4 address, or select a specific
assigned address with `INTERFACE@IP`. Each pair and size uses a separate port
range. TCP and UDP can reuse a local netdev and address across pairs. RoCE pairs
use distinct, non-loopback IPv4 addresses on RoCE-capable interfaces. A RoCE
pair can use two IP addresses on the same netdev for a local smoke test.
Pairs that use different netdevs need an RDMA CM route between the two
addresses on the host. The first endpoint opens the connection to the second,
including in bidirectional mode. The RoCE engine has 128 local connection
slots. Each queue uses one slot on each side, so a same-host run with eight
pairs supports up to eight queues per pair.
For example, this command creates two sets of TCP connections on loopback.

```bash
daqiri_perftest bw --transport tcp --topology same-host \
  --interface-pair lo@127.0.0.1,lo@127.0.0.1 \
  --interface-pair lo@127.0.0.1,lo@127.0.0.1 \
  --bidirectional --queues 2 --message-size 1024
```

Explicit `--app-cores`, `--tx-cores`, and `--rx-cores` lists follow the order
of the pair options. Within each pair, list the second endpoint's queues in
ascending order, then the first endpoint's. With two pairs and two queues, supply one CPU value
or eight values per list. For one-way traffic, the lists still have one entry
per lane. The TX and RX pollers use only the entries for their active lanes.

The launcher groups physical counters by the kernel's `phys_switch_id` and
`phys_port_name`. When those identifiers are unavailable or ambiguous for the
test setup, pass one `--physical-port-group INTERFACE[,INTERFACE...]` per
physical port. Include each PCI-backed test interface exactly once. Group
interfaces together only when they expose counters for the same physical port.
Application bandwidth remains available when physical counters cannot be grouped.

## Run a cabled benchmark recipe

The standalone harness runs `daqiri_perftest` across the cases and repeats in a
recipe. The [DGX Spark recipe](https://github.com/NVIDIA/daqiri/blob/main/benchmarks/recipes/dgx-spark-cabled.yaml)
runs the full one-way suite and two bidirectional raw ibverbs cases at the
negotiated link speed. Bidirectional testing uses one queue pair per port at
4,160 and 8,064 B L2, and two queue pairs per port at 4,096 and 8,192 B L2. The
[DGX Spark loopback report](performance-dgx-spark.md#single-host-loopback-benchmarks)
records the link speeds used for its measurements.
The [IGX Thor recipe](https://github.com/NVIDIA/daqiri/blob/main/benchmarks/recipes/igx-thor-cabled.yaml)
is provisional.

### Prepare the cable and local setup

Keep the raw interfaces in the calling namespace. The IP client and server
need distinct namespaces so traffic crosses the cable. On Spark, bind TX and RX
to PFs on different PCIe attachments for every bandwidth case, including raw
ibverbs, RoCE, TCP, and UDP. Use `readlink -e /sys/class/net/NETDEV/device`
in the endpoint's namespace to find its PCIe root (the `pciNNNN:NN` component
in the resolved path). Use `phys_port_name` to identify each physical port.
The direct echo latency case can use PFs on the same attachment through a
case-specific setup override.

If the raw cases leave an unused PF on each physical port, reserve those PFs
for the IP namespaces. With three PFs needed by the raw cases, you can keep
an IP server PF in the calling namespace and move only the IP client PF.
Give the calling namespace a name with `sudo ip netns attach "$SERVER_NS" "$$"`
and configure the two IP endpoints on a dedicated test subnet. The IP server
can share the raw interfaces' namespace while still using a different PCIe
attachment from the IP client. Record both
namespace names in the setup file. After the runs, return the client PF and
restore the original IP and management settings before removing the temporary
namespace names. Use the phase-by-phase procedure below when the hardware
requires moving both ports.

Bring up both ports and set MTU 9000 on both raw interfaces for the Spark
recipe. Use a 4,096-byte PCIe Max Read Request Size (MRRS) on the participating
raw PFs. [System configuration guide](../tutorials/system_configuration.md#step-3-maximize-the-nics-max-read-request-size-mrrs)

Leave the dedicated benchmark interfaces without NetworkManager connection
profiles while they are in use. On NetworkManager-managed hosts, you can mark
these interfaces unmanaged before moving them and restore their prior
management settings after returning them.
For dedicated IP PFs, set `CLIENT_IF` and `SERVER_IF` for the namespace helper. The
helper moves those interfaces into its namespaces and replaces their IP
configuration. Prepare these namespaces for the RoCE, TCP, and UDP cases.

```bash
sudo env CLIENT_IF="$CLIENT_IF" SERVER_IF="$SERVER_IF" \
  ./scripts/setup_cabled_loopback_netns.sh --platform dgx-spark up
```

Save the local bindings outside the checkout. For example, use
`$HOME/.config/daqiri/dgx-spark-cabled.yaml` and replace the placeholders with
your netdevs, namespaces, and IPv4 addresses.

```yaml
raw:
  tx_port: <raw-initiator-netdev-or-bdf>
  rx_port: <raw-responder-netdev-or-bdf>
ip:
  tx_port: <ip-client-netdev>
  rx_port: <ip-server-netdev>
  tx_netns: <client-namespace>
  rx_netns: <server-namespace>
  tx_address: <client-ipv4-address>
  rx_address: <server-ipv4-address>
cases:
  udp-2-pairs:
    tx_app_cores: "<tx-worker-cpu-1>,<tx-worker-cpu-2>"
    rx_app_cores: "<rx-worker-cpu-1>,<rx-worker-cpu-2>"
    rx_cores: "<rx-io-cpu-1>,<rx-io-cpu-2>"
```

The `udp-2-pairs` override matches the CPU placement used for the pinned
two-pair UDP results. Replace each placeholder with a CPU ID available to
the benchmark. Give the socket RX I/O threads (`rx_cores`) cores separate
from the TX and RX application workers.

The direct echo case can also have its own `tx_port`, `rx_port`, and
distinct `tx_app_cores` and `rx_app_cores`. Shared raw application and
poller CPU bindings apply to the raw bandwidth cases.

### Verify the link and disable Ethernet pause

Connect the two physical ports with a cable that supports the desired rate.

Before running the suite, disable global 802.3x TX and RX pause on both ends and
all participating siblings. Set `RAW_TX_IF` and `RAW_RX_IF` to the raw netdev
names even if the setup YAML uses PCI addresses. The last two commands use the
namespace helper's default names for the IP interfaces.

```bash
configure_link() {
  local dev=$1
  shift
  sudo "$@" ethtool -A "$dev" autoneg off rx off tx off &&
    sudo "$@" ethtool -a "$dev" &&
    sudo "$@" ethtool "$dev" | grep -E 'Speed:|Link detected:'
}

configure_link "$RAW_TX_IF"
configure_link "$RAW_RX_IF"
configure_link "$CLIENT_IF" ip netns exec dq_wire_client
configure_link "$SERVER_IF" ip netns exec dq_wire_server
```

Verify that TX and RX pause both read `off`, each interface reports
`Link detected: yes`, and all speeds match the intended rate.
Repeat `configure_link` for every case-specific raw netdev, such as a separate
direct-echo PF.

### Run and render the report

Run all 19 Spark cases in one invocation at the negotiated link speed.

```bash
sudo python3 scripts/run_benchmark_harness.py \
  --recipe benchmarks/recipes/dgx-spark-cabled.yaml \
  --setup "$HOME/.config/daqiri/dgx-spark-cabled.yaml" \
  --perftest ./build/daqiri_perftest --require-no-pause \
  --output-dir results/dgx-spark-cabled
```

Append `--dry-run` to validate the generated configurations without sending
traffic. The harness records the negotiated speeds and checks Ethernet pause and
the Spark bandwidth PCIe requirement before the suite and again before each
case sends traffic. It checks both endpoints in their own namespaces. If a
recheck fails, that case is skipped and its plan records the failure. Each suite saves `report.md`, its recipe and local
setup, and the resolved plans, JSON, logs, and sample CSVs. The manifest records
the requested checks and each guarded case plan records the observed state.
Keep the evidence bundle local when sharing results. Use `--source-revision`
to identify a build made from a source snapshot. Use `--render-report` to render
the report again from the saved data.

```bash
python3 scripts/run_benchmark_harness.py --render-report results/dgx-spark-cabled
```

When the raw and IP cases need to move the same netdevs, use the appropriate
names in each section of the same setup file. Run with `--case-family raw`
while both ports are in the calling namespace. Then move them with the
namespace helper, check the link and pause state inside each namespace, and run
with `--case-family ip` into a separate output directory. The two reports cover
the full suite. Use the helper's `down` command to return the interfaces after
the benchmarks.

### Adapt a recipe

Recipes use `schema: 1`, a `title`, a `platform`, an ordered `cases` list,
and optional `defaults`, `link_profiles`, and `require_distinct_pcie_attachments`.
Set `require_distinct_pcie_attachments: true` to require different TX and RX
PCIe roots in bandwidth cases. Each case has an `id`, `title`,
and `options`. Option names match harness flags with underscores, and lists
represent repeated flags. `link_profiles` keys are quoted positive integers
in Gbps. A profile of `{}` runs every case. A profile with `cases` runs its
listed case IDs in recipe order. Each entry maps a case ID to option overrides
or `{}` to keep its settings. Recipes with profiles require `--link-speed-gbps`
to select a declared speed. `--case-family` can narrow the selected cases further.

The harness applies recipe defaults, case options, and link-profile overrides,
then the local setup's `defaults`, `raw` or `ip`, and case-specific bindings,
in that order.

Point benchmarks can use `daqiri_perftest` directly. For repeated point
sweeps, use `python3 scripts/run_benchmark_harness.py --help` to see the
harness flags. In recipes, raw packet sizes are L2 frame bytes excluding FCS.
The generated Markdown tables show UDP payload bytes for raw cases and
application payload bytes for IP cases. Raw app rates still count L2 frame
bytes. The latency tables show per-repeat hardware echo and available one-way
measurements. For each payload, pool rows from the initiator's
`client/samples.csv` once per repeat. The responder CSV contains a copy of
those samples. Keep rows with nonempty `hardware_ns` and
`hardware_method=reply_rx_hw_minus_request_tx_cqe`.
Sort those hardware RTT samples and compute the minimum, median (p50), and
nearest-rank p99 (rank `ceil(0.99 × sample count)`).
Raw ibverbs bandwidth and one-way UDP bandwidth cases can set
`adaptive_no_drop: true`. The harness measures an unpaced baseline, then
searches for a loss-free pacing rate when needed. In bidirectional raw ibverbs,
every TX queue on either port gets the same cap. Each direction must reach at
least 98% of its requested rate, account for every packet, and have matching
physical-port counters in every confirmation repeat. Raw ibverbs pacing
qualification includes the Ethernet preamble and inter-frame gap, while the
reports show the measured PHY rates. UDP pacing uses the payload rate of each
TX queue. For fixed-rate raw ibverbs trials, set `pacing_gbps`. An adaptive case exits with a failure status if any size
lacks both a loss-free unpaced baseline and a verified paced fallback. The
attempts and no-drop verdict are retained in the results.


## Control the workload

- `--packet-size` and comma-separated `--packet-sizes` select raw Ethernet L2 frame bytes excluding FCS. `--message-size` and `--message-sizes` select application message bytes. Use one size selector per run. The original `--size` and `--sizes` keep their transport-dependent units.
- `--queues` assigns one steering flow per raw queue, one RC connection per RoCE queue pair, or one endpoint per TCP/UDP queue pair. Socket ports increment for each queue and each sweep size.
- `--pacing-gbps N` requests a whole Gbps cap per active TX queue for raw ibverbs or UDP bandwidth. Raw ibverbs uses [TX queue hardware pacing](../api-reference/configuration.md#transmit-configuration-tx). UDP schedules send batches at the requested application payload rate in software. Omit the option or pass `0` for unpaced traffic. Paired roles must request the same rate. JSON `settings.requested_pacing_gbps` records the request separately from achieved throughput.
  In paired same-host UDP bandwidth, explicitly passing `--pacing-gbps 0` keeps sends unpaced and aligns the phases on the peers' shared monotonic clock. Positive targets also use aligned phases. Both peers must support this handshake. Omitting the option uses ordinary unpaced operation.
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
