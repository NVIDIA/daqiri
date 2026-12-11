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

## Sweep cabled raw Ethernet bandwidth

With two PCI-backed Ethernet ports on the same host connected by a cable, run
the standalone harness from the source tree. It sends traffic from
`--tx-port` to `--rx-port` unpaced by default. Each port can be a netdev or
PCI BDF. Set `RAW_TX_IF` and `RAW_RX_IF` to those values in the shell
examples. Prepare the links and MTU for the sizes you plan to test. Before
each live attempt the harness reads both MTUs and requires enough room for
the requested frame and,
for ibverbs, any jumbo queue memory layout that would trigger an MTU increase.
For DPDK, the harness records each port's MTU and sizes default queue buffers
to preserve it while sending the requested frame size. It rejects any DPDK
queue layout that would change the port MTU, including explicit overrides.

```bash
sudo python3 scripts/run_benchmark_harness.py --perftest ./build/daqiri_perftest \
  --tx-port "$RAW_TX_IF" --rx-port "$RAW_RX_IF" --engine ibverbs --engine dpdk \
  --packet-size 64 --packet-size 4096 --queues 1 --repeats 2 \
  --warmup-seconds 2 --seconds 10 --output-dir results/cabled-baseline
```

Append `--dry-run` to print the exact commands and have perftest generate and
natively validate the YAML for each attempt without sending traffic or
creating the results directory. The harness uses `host_pinned` payloads on
DGX Spark and CUDA-visible integrated-only systems. On detected IGX systems
it uses `device` when a CUDA-visible discrete GPU reports CUDA DMA-BUF support.
DPDK puts the first 42 TX bytes in CPU-accessible memory. When detection
cannot establish placement, the harness reports the uncertainty and uses
perftest's engine defaults. Ordered `--tx-mr` and `--rx-mr` overrides take
precedence for their respective direction.

Use a fresh results directory for each invocation. It contains the command
plan and a `summary.csv` with interval TX/RX counts and rates, drain and error
counts, and the sender-TX and receiver-RX PHY evidence that perftest could
collect. PHY packet deltas span the case and PHY rates use the stable samples
from the measurement interval. Each attempt keeps commands, exit status, validated YAML,
logs, and any perftest JSON with per-queue measurements. The harness continues
after failed attempts and exits nonzero if any attempt failed.

### Find the highest tested no-drop pacing rate

For raw ibverbs bandwidth, repeat `--pacing-gbps` to try distinct whole-Gbps
caps per active TX queue. The harness runs every packet size and rate for each
requested repetition. Pass `--pacing-gbps 0` to include an unpaced control.
Run `--dry-run` first to check the effective queue settings.

```bash
sudo python3 scripts/run_benchmark_harness.py --perftest ./build/daqiri_perftest \
  --tx-port "$RAW_TX_IF" --rx-port "$RAW_RX_IF" --engine ibverbs \
  --packet-size 64 --packet-size 1024 --queues 2 --repeats 2 \
  --pacing-gbps 0 --pacing-gbps 5 --pacing-gbps 10 --pacing-gbps 20 \
  --seconds 10 --output-dir results/cabled-no-drop
```

The attempt name includes the per-queue rate. `summary.csv` and each
`attempt.json` record the requested per-queue and aggregate caps separately
from the measured sender TX and receiver RX PHY medians. A positive request
reaches its target when the sender's median stable `tx_bytes_phy` rate is at
least 98% of the aggregate cap. The 2% tolerance allows for sampling variation.
Install `mlnx_perf` for stable PHY rates and `ethtool` for packet counters.
Wire evidence requires positive directional PHY medians and each directional
PHY packet delta to cover the corresponding application packet count. The
case-wide PHY deltas can include warmup and background traffic.

Application delivery is loss-free when every paired queue has traffic,
reports zero application errors, and has as many TX submissions as measured
RX packets plus RX drain packets. `loss_status`, `loss_reasons`,
`wire_evidence`, and `rate_status` describe those outcomes independently.
`no-drop-summary.json` gives the highest positive request per frame size whose
every repeat completed with loss-free delivery, wire evidence, and the target
rate. A frame size with no qualifying request has a null result. If the sweep
is interrupted during an attempt, the summary sets `interrupted` to `true` and
reports results for any rates that already qualified in every repetition. A
completed measurement can show loss, missing wire evidence, or a rate below
target and still count as a successful harness attempt.

### Search for a no-drop rate after the unpaced baseline

Add `--adaptive-no-drop` to a raw ibverbs or UDP bandwidth run to select
pacing targets at runtime. Use it by itself as the pacing option. This raw
ibverbs example measures a 64-byte UDP payload and an 8,064-byte jumbo L2 frame.

```bash
sudo python3 scripts/run_benchmark_harness.py --perftest ./build/daqiri_perftest \
  --tx-port "$RAW_TX_IF" --rx-port "$RAW_RX_IF" --engine ibverbs \
  --packet-size 106 --packet-size 8064 --repeats 3 --seconds 30 \
  --adaptive-no-drop --output-dir results/cabled-adaptive-no-drop
```

The harness runs all requested unpaced repeats first. A frame or message size whose
unpaced repeats are all loss-free with directional PHY evidence needs no
pacing. When the baseline shows loss with usable directional PHY samples,
the first probe uses the median unpaced TX rate divided by the number of TX
queues and rounded down to whole Gbps. Raw ibverbs uses TX PHY throughput
and UDP uses TX application payload throughput. The upper bound is the TX
netdev's reported link speed divided by the number of queues, capped at the
native pacing maximum. If the link speed is unavailable, the observed
unpaced rate supplies the upper bound.

The harness bisects at whole-Gbps steps. A probe uses one full-duration
repeat. An under-target probe can lower the search ceiling and is reported
separately from measured packet loss at the requested rate. Missing evidence
and execution failures are recorded. If either prevents classification of a
probe, the harness stops bisecting that interval and can confirm a qualifying
rate it already found. Confirmation runs the remaining repeats at the best
qualifying target and searches below it if a repeat fails to qualify. The
verdict gives the highest verified target among those tested and the median
receiver PHY rate across its qualifying repeats. Unpaced RX medians use
repeats with usable directional PHY measurements. For UDP, the verdict also
reports application RX payload rates. Both peers must report matching
measurements and the same monotonic measurement window. Each TX queue must
submit at least 98% of its requested payload rate, and each matching RX
queue must account for those messages across measurement and drain with zero
application errors. Directional PHY samples and packet deltas verify that
the traffic crossed the cable. The output uses the same
`plan.json`, `summary.csv`, per-attempt artifacts, and `no-drop-summary.json`
paths as a fixed sweep.

`--dry-run` validates the unpaced configurations and one 1 Gbps example per
frame or message size. Live probes and confirmation attempts use the same duration,
memory settings, and queue layout as the unpaced attempts. The harness checks
the recorded warmup setting and measurement duration for every lane. It saves
each selected attempt in `plan.json` before launching it.

### Run FFT or GEMM on received payloads

Add `--workload fft`, `--workload gemm`, or `--workload gemm_fp16` to a
raw ibverbs bandwidth run. The cabled harness takes the same options as
`daqiri_perftest`. Use a single full-frame `host_pinned` or `device` RX
memory region per queue. Its affinity selects the CUDA device.

```bash
sudo python3 scripts/run_benchmark_harness.py --perftest ./build/daqiri_perftest \
  --tx-port "$RAW_TX_IF" --rx-port "$RAW_RX_IF" --engine ibverbs --packet-size 8192 \
  --workload fft --workload-window-packets 1024 --workload-fft-len 1024 \
  --seconds 10 --output-dir results/cabled-fft
```

Each receiving queue gathers a window of 1,024 packets by default. Set
`--workload-window-packets` to change the window independently of the polling
batch size. The GPU gathers the UDP payload of each received packet in arrival
order, skipping the 42-byte Ethernet/IPv4/UDP header and any Ethernet padding.
Windows may span several bursts. The older example runner's raw workload
uses sequence-number reorder. For paired native runs, pass the same workload
settings on both roles.

FFT runs as many complete single-precision complex transforms as fit in a
window. `--workload-fft-len` sets the transform length, which defaults to
1,024. GEMM reads a square matrix from the start of each window.
`--workload-gemm-dim` defaults to 1,024 and accepts multiples of 8 starting at 64.
Choose a window with enough payload for one FFT or one GEMM input matrix.
For smaller frames, reduce the compute shape or increase the window.

Application bandwidth includes the time spent gathering and executing the
GPU workload. The worker counts a full window after CUDA completes the
operation. A burst dequeued before the measurement deadline can finish its
GPU work after the deadline. Warmup executes the same workload. Incomplete
windows are discarded at phase boundaries, and drain traffic is counted separately.
`perftest.json` reports completed windows, payload bytes in those windows,
the bytes read by the chosen FFT or GEMM, and partial-window
packets for each measured RX queue. The harness aggregates those counters in
`summary.csv`. The attempt fails if any receiving queue completes zero windows.

## Sweep cabled RoCE, TCP, and UDP bandwidth

Prepare two cabled PCI Ethernet ports in separate network namespaces, each
with its own IPv4 address and a direct route to the peer. Configure the MTUs
and, for RoCE, make the RDMA devices and GIDs usable inside the namespaces.
Set the IP interface, namespace, and address variables below from that
configuration. The harness uses the existing namespaces, link configuration,
and routes.
Use a separate invocation for raw Ethernet, which uses ports in the calling
network namespace.

```bash
sudo python3 scripts/run_benchmark_harness.py --perftest ./build/daqiri_perftest \
  --tx-port "$CLIENT_IF" --rx-port "$SERVER_IF" \
  --tx-netns "$CLIENT_NS" --rx-netns "$SERVER_NS" \
  --tx-address "$CLIENT_IP" --rx-address "$SERVER_IP" \
  --transport roce --transport tcp --transport udp \
  --message-size 1024 --message-size 4096 --queues 1 \
  --warmup-seconds 2 --seconds 10 --output-dir results/cabled-ip
```

`--message-size` is application payload in bytes. TCP and RoCE accept up to
2,147,483,647 bytes, subject to available memory and RoCE adapter limits.
UDP supports up to 65,507 bytes and must fit the smallest link or route MTU
after 28 bytes of IPv4 and UDP headers. Each selected size applies to every
selected transport, so use a separate sweep for TCP or RoCE messages that
exceed the UDP limit.
To match the legacy 1 MiB TCP cell's message and batch sizes, use
`--transport tcp --message-size 1048576 --batch-size 1`.

TCP and UDP use host memory. RoCE uses the platform memory detection described
above and defaults to `host_pinned` when placement is unknown. Use a
`daqiri_perftest` launcher built from the same checkout as the harness so it
can accept the detected placement. The native RoCE defaults use a nominal
256 MiB budget per generated region to size buffers,
queue depths, and the indirect batch for each attempt. Explicit `--batch-size`,
`--tx-depth`, `--rx-depth`, `--tx-mr`, and `--rx-mr` settings take precedence.
Run a separate RoCE matrix when using device-memory overrides.

Use `--tx-app-cores` and `--rx-app-cores` to pin the sender and receiver
application threads. `--rx-cores` assigns indirect receive pollers, including
when supplied for RoCE. `--tx-cores` assigns RoCE send pollers. The native
client retries its startup connection for `--peer-timeout` seconds. Override
the harness deadline with `--attempt-timeout` if needed. Set `--control-port`,
`--server-port`, and `--client-port` to select a different control port and
starting data ports as applicable to the transport.

Append `--dry-run` to check the namespace bindings and routes, validate both
role configurations, and print each YAML without sending traffic. The harness
checks each TCP or UDP queue's actual source and destination ports in both
namespaces. Each live
attempt saves separate `server` and `client` YAML, logs, and native JSON. The
summary checks that the two reports agree and counts each endpoint once.
It records application rates, measurement durations, drain and error counts,
and the directional physical-port samples. `wire_evidence` records path
evidence separately from attempt status. A verified path requires positive
stable sender TX and receiver RX PHY byte-rate samples. A TCP control handshake
can increment PHY packet counters by itself, so check `wire_evidence` before
using a completed attempt as a cabled result.

## Sweep cabled latency

Add `--test lat` to either cabled harness command and use `--samples` and
`--warmup-samples` in place of the bandwidth durations. Each queue measures
10,000 probes after 1,000 warmup probes by default. Latency uses a batch size
of 1 and defaults to 64 bytes. Raw sizes are L2 frame bytes excluding FCS.
RoCE, TCP, and UDP sizes are application payload bytes with an 8-byte minimum.
`--timeout` sets the native per-probe and phase timeout, which defaults to
5 seconds. For paired IP runs, `--attempt-timeout` overrides the harness
deadline, which accounts for peer setup, probe count, and a possible retry
with CPU timing. `--realtime-priority` requests `SCHED_FIFO` for the application
threads where permitted.

```bash
sudo python3 scripts/run_benchmark_harness.py --perftest ./build/daqiri_perftest \
  --test lat --tx-port "$RAW_TX_IF" --rx-port "$RAW_RX_IF" --engine ibverbs \
  --packet-size 64 --packet-size 1024 --repeats 2 --output-dir results/raw-lat-direct
```

Raw ibverbs and RoCE default to direct polling. DPDK, TCP, and UDP use
indirect polling. To compare raw ibverbs polling modes, repeat the command
with `--tx-poll indirect --rx-poll indirect` and a fresh results directory.
Explicit poller cores select indirect polling for that direction. For paired
RoCE, `--tx-cores` applies to the client TX poller and `--rx-cores` applies
to the server RX poller. `--tx-app-cores` and `--rx-app-cores` pin the two
peers' application threads independently.

`summary.csv` records attempt status. `latency.csv` records one row per
queue and direction per attempt with software and hardware sample counts,
minimum, median, p95, p99, maximum, timing methods, and timeouts. Each attempt
retains the native `perftest.json`, `samples.csv`, validated YAML, and logs,
with separate artifacts for each IP peer. The participant configuration in
`perftest.json` records the settings used at runtime, including any fallback.
Both peers report the same measurements, so the
harness checks agreement and writes each queue once. Software values use
same-host one-way timing or application RTT according to the method column.
Hardware values are signed nanoseconds and hardware statistics are blank when
timestamps are unavailable. Native latency collects no PHY counters, so the
harness marks the wire path unverified.

Use the [example benchmark runner](https://github.com/nvidia/daqiri/blob/main/examples/run_cabled_loopback_bench.sh)
to reproduce its published platform profiles, including its specific latency
settings, pacing controls, and RoCE/TCP/UDP and raw GPU workloads.

## Run the DGX Spark cabled bandwidth recipe

`benchmarks/recipes/dgx-spark-cabled.yaml` runs unpaced bandwidth for raw
ibverbs, RoCE, TCP, and UDP. Each baseline uses three measurements per
matrix point. Raw ibverbs measures for 12 seconds after a 2-second warmup,
as in the [published unidirectional run](performance-dgx-spark.md#unidirectional-raw-ethernet-throughput).
RoCE, TCP, and UDP measure for 30 seconds. The raw ibverbs and UDP cases
search for paced rates when the unpaced baseline shows packet loss. Raw
Ethernet and RoCE use one queue pair. TCP and UDP each use one, two, and
four pairs. Raw sizes are L2 frame bytes excluding FCS, including the
106-byte frame that carries a 64-byte UDP payload. IP sizes are application
message bytes.

Supply the local ports and namespace bindings in a separate YAML file passed
to `--setup`. Keep the raw interfaces in the calling network namespace and
put the IP interfaces in separate namespaces. The setup helper can select
carrier-up RoCE interfaces on different physical ports. Set `CLIENT_IF` and
`SERVER_IF` to select specific interfaces. The helper recreates its namespaces
and moves the selected interfaces after flushing their addresses.

```bash
sudo env CLIENT_IF="$CLIENT_IF" SERVER_IF="$SERVER_IF" \
  ./scripts/setup_cabled_loopback_netns.sh --platform dgx-spark up
```

The helper configures only the IP interfaces. Bring up both raw interfaces
and verify carrier and an MTU of at least 8,050 bytes for the 8,064-byte L2
frame. In the IP namespaces, verify carrier, direct peer routes, a path MTU
of at least 8,028 bytes for the 8,000-byte UDP messages, and usable RoCE
devices and GIDs. Use the namespace names and IPv4 addresses reported by the
helper or inspect the ones you configured with `ip netns list` and
`ip -n "$CLIENT_NS" -4 address show dev "$CLIENT_IF"` and the equivalent
server command. Replace each placeholder below with the corresponding local
value and save the file as `$HOME/.config/daqiri/dgx-spark-cabled.yaml` outside
the checkout.

```yaml
raw:
  tx_port: <raw-tx-netdev-or-bdf>
  rx_port: <raw-rx-netdev-or-bdf>
ip:
  tx_port: <ip-tx-netdev>
  rx_port: <ip-rx-netdev>
  tx_netns: <ip-tx-namespace>
  rx_netns: <ip-rx-namespace>
  tx_address: <ip-tx-ipv4-address>
  rx_address: <ip-rx-ipv4-address>
```

Native perftest selects CPUs from the allowed affinity mask and resolves
explicitly named interfaces. With `--interface-pair` it can infer an IP
endpoint when the named interface has a single IPv4 address in the current
namespace. The cabled recipe uses the explicit ports, namespaces, and
addresses supplied to the harness. Use the setup file to pin threads when
the automatic CPU assignments for the two IP workers overlap.

The harness selects `host_pinned` payload memory for raw Ethernet and RoCE
on DGX Spark. Raw ibverbs uses indirect polling and a batch size of 256.
The published raw run used a 200 GbE link, Ethernet pause in both
directions, and a PCIe maximum read request size of 4096 bytes. Those
link and PCIe settings are configured on the host.
RoCE uses a batch size of one and the TX depths from the
[historical 100 GbE report](performance-dgx-spark.md#roce-rc-send-throughput-by-message-size_1).
It tests both the legacy runner's 8,000,000-byte message and the report's
8 MiB message. The legacy runner's 1 GiB receive-region cap gives RX depths
of 134 and 128 for those sizes. The smaller messages use RX depth 512.
Each RoCE buffer holds one message, and the buffer count in each direction
matches that direction's work-request depth.
RoCE defaults to indirect TX and direct RX. To match the historical indirect
polling on both sides, bind the pollers with `tx_cores` and `rx_cores` in each
RoCE case's setup. TCP uses a batch size of one and
64 host buffers of 1 MiB per queue in each direction. UDP uses the harness
and perftest defaults for batching and host memory capacity.

From the repository root, use a perftest build with the `ibverbs` engine.
Run with `--dry-run` to validate the generated configurations without
sending traffic or creating the results directory.

```bash
sudo python3 scripts/run_benchmark_harness.py \
  --recipe benchmarks/recipes/dgx-spark-cabled.yaml \
  --setup "$HOME/.config/daqiri/dgx-spark-cabled.yaml" \
  --perftest ./build/daqiri_perftest --output-dir results/dgx-spark-cabled --dry-run
```

Omit `--dry-run` to run the measurements. The results directory contains
`report.md`, copies of the recipe and setup file, the resolved plans, and the
per-attempt evidence. The report summarizes the platform, settings, and results.
Host and endpoint identifiers, CPU assignments, and diagnostic messages are
recorded in the local evidence bundle. For builds from a source snapshot,
use `--source-revision` to record its revision or digest. Regenerate the report
from the saved bundle without accessing benchmark hardware.

```bash
python3 scripts/run_benchmark_harness.py --render-report results/dgx-spark-cabled
```

The version-1 recipe format has a `title`, `platform`, optional `defaults`,
and an ordered `cases` list. Each case has a unique `id`, a `title`, and
`options`. Use harness flag names with underscores, such as `rx_mr` and
`pacing_gbps`. A list represents a repeated flag. A case option replaces the
corresponding default. Set `adaptive_no_drop: true` on a raw ibverbs or UDP
bandwidth case to enable adaptive pacing.

The optional setup file accepts `defaults` for all cases, `raw` and `ip`
for the corresponding transports, and `cases` keyed by recipe case ID.
Each layer overrides the same fields from the preceding layer. The harness
applies recipe defaults, recipe case options, setup defaults, setup options
for the transport, then setup options for the case. Setup fields are
`tx_port`, `rx_port`, `tx_netns`, `rx_netns`, `tx_address`, `rx_address`,
`master_core`, `app_cores`, `tx_cores`, `rx_cores`, `tx_app_cores`, and
`rx_app_cores`. Use a single CPU number or a comma-separated string for
the fields ending in `_cores`.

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
