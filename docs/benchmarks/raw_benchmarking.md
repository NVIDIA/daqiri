---
hide:
  - navigation
---

# Raw Ethernet Benchmarking

Use [DAQIRI perftest](perftest.md) to measure raw Ethernet bandwidth and
latency with the DPDK or ibverbs engine. [Build perftest](perftest.md#build-perftest)
with the engine you plan to use. For NIC or GPU tests, prepare the host using
the [System Configuration](../tutorials/system_configuration.md) guide.

## Configure hugepages first

DPDK uses hugepage-backed packet buffers by default. Size the pool to the
generated configuration's `memory_regions` plus DPDK overhead. Use
`--dry-run` to inspect the generated regions and check the current host
allocation with:

```bash
grep Huge /proc/meminfo
```

For a persistent allocation across reboots, use the grub recipe in [Step 4 of System Configuration](../tutorials/system_configuration.md#step-4-enable-huge-pages).

## Running the DAQIRI container

If you built DAQIRI using the container approach, use the following command to launch the container with Raw Ethernet (DPDK) and GPU support. The host system must be fully configured (see [System Configuration](../tutorials/system_configuration.md)) before the container can access the NIC and GPU hardware.

```bash
docker run --rm -it --privileged \
  --runtime=nvidia \
  --network=host \
  -v /dev/hugepages:/dev/hugepages \
  daqiri:local bash
```

??? info "Explanation of container flags"

    | Flag | Purpose |
    |------|---------|
    | `--privileged` | DPDK requires raw access to NIC hardware, PCI devices, and hugepage files. |
    | `--runtime=nvidia` | Makes the host GPU visible inside the container via the NVIDIA Container Toolkit |
    | `--network=host` | Shares the host network namespace so DPDK can discover the physical NIC interfaces and their PCIe topology |
    | `-v /dev/hugepages:/dev/hugepages` | Mounts the hugepage filesystem for DPDK memory allocation (`--privileged` alone does not cover mounted filesystems) |

!!! warning "Hybrid iGPU + dGPU hosts (IGX Thor)"

    Select the discrete GPU by UUID in both visibility variables:

    ```bash
    nvidia-smi --query-gpu=index,name,uuid --format=csv   # on the host

    docker run --rm -it --privileged \
      --runtime=nvidia \
      --network=host \
      -e NVIDIA_VISIBLE_DEVICES=GPU-<uuid> \
      -e CUDA_VISIBLE_DEVICES=GPU-<uuid> \
      -v /dev/hugepages:/dev/hugepages \
      daqiri:local bash
    ```

    Use CUDA ordinal **0** as the affinity in perftest device memory region options.

## Update the loopback configuration

Perftest resolves interface names to PCI addresses and reads their MACs.
Select the appropriate topology and append `--dry-run` to inspect the
generated queue, flow, and buffer configuration. For applications that
load YAML directly, see the [raw TX/RX example config](https://github.com/NVIDIA/daqiri/blob/main/examples/daqiri_bench_raw_tx_rx.yaml)
and the [multi-queue example config](https://github.com/NVIDIA/daqiri/blob/main/examples/daqiri_bench_raw_tx_rx_4q.yaml).

### Cross-host two-DGX-Spark loopback

Use the two connected data interfaces, each peer's MAC, and a reachable
server IP for the TCP control connection. Replace the example values below.
Start the server before running the client:

```bash
# On the server.
sudo "$(command -v daqiri_perftest)" bw --transport raw --engine ibverbs \
  --topology two-host --role server --interface enP2p1s0f1np1 \
  --peer-mac 02:00:00:00:00:01 --control 192.0.2.2:18500 \
  --packet-size 1024 --json raw-server.json

# On the client.
sudo "$(command -v daqiri_perftest)" bw --transport raw --engine ibverbs \
  --topology two-host --role client --interface enP2p1s0f0np0 \
  --peer-mac 02:00:00:00:00:02 --control 192.0.2.2:18500 \
  --packet-size 1024 --json raw-client.json
```

Use `lat` on both roles for an application round trip. With raw ibverbs,
add `--hardware-rtt` on both roles to collect the initiator's hardware
interval when timestamp checks pass. For RoCE on the same hosts, use the
[paired RoCE instructions](socket_benchmarking.md#run-the-rdma-roce-benchmark).

## Run the loopback test

To exercise raw DPDK locally without a NIC, use software loopback. This
path returns the submitted buffers in software and uses one queue pair.

```bash
sudo "$(command -v daqiri_perftest)" bw --transport raw --engine dpdk \
  --topology sw-loopback --packet-size 1024 --json dpdk-software.json
```

For wire bandwidth, supply the netdevs at both ends of an installed cable.
Use `--engine ibverbs` for the example below, or `--engine dpdk` with a
DPDK build and an mlx5 adapter that supports hardware steering.

```bash
sudo "$(command -v daqiri_perftest)" bw --transport raw --engine ibverbs \
  --topology same-host --client-interface eth1 --server-interface eth2 \
  --packet-size 1518 --json raw-wire.json
```

For multiple cabled raw ibverbs pairs, use [perftest interface
pairs](perftest.md#same-host-bandwidth-with-multiple-interface-pairs).

### Direct-polling latency sweep

Raw ibverbs latency defaults to direct TX and RX polling. Perftest sends
one probe at a time and reports application and available hardware timing.
Packet sizes count L2 frame bytes excluding FCS.

```bash
sudo "$(command -v daqiri_perftest)" lat --transport raw --engine ibverbs \
  --topology same-host --client-interface eth1 --server-interface eth2 \
  --packet-sizes 64,128,256,512,1024 --samples-csv raw-probes.csv
```

Use `--tx-poll indirect --rx-poll indirect` to measure the worker handoff
path, or `--realtime-priority 80` to use `SCHED_FIFO` when permitted.
See [perftest timing boundaries](perftest.md#interpret-the-result) and the
[raw latency example source](https://github.com/NVIDIA/daqiri/blob/main/examples/raw_latency_bench.cpp)
for the application implementation used in the IGX Thor report.

### Single-port hardware loopback without a cable

On mlx5 systems with an enumerated port that supports hardware loopback,
perftest can send packets back through that port internally. The generated
UDP steering rules select one receive queue per lane.

```bash
sudo "$(command -v daqiri_perftest)" bw --transport raw --engine ibverbs \
  --topology hw-loopback --interface eth1 --queues 2 --packet-size 1024
```

Use `lat` with the same topology to measure the local path one probe at a
time. Physical counters should stay flat while the DAQIRI queues and
hardware-loopback counters advance.

#### Performance testing in hardware-loopback mode

Hardware-loopback traffic stays inside one NIC. With device buffers, each packet also
traverses the local GPU-to-NIC and NIC-to-GPU DMA paths. Label this result as
**hardware-loopback throughput** and compare it with runs using the same setup.

Run the benchmark for at least 10 seconds and monitor the network interface at the same time:

```bash
sudo mlnx_perf -i <netdev> -t 1
```

For `loopback: "hw"`, report `vport_loopback_bytes`. This is the total loopback rate across all
queues. Do not add the TX and RX rates because they represent the same packets and would count the
traffic twice. Ignore the partial readings while the benchmark starts and stops; use the stable
one-second readings in the middle of the run. The `*_bytes_phy` and `*_packets_phy` counters should
remain flat, confirming that the traffic did not cross a cable. Use DAQIRI's per-queue counters to
check that packets reached the expected queues and that no packets were dropped.

Record the packet size, queue count, buffer memory type, and NIC/GPU model.

## Application examples

Perftest measures transport I/O. For application-specific processing and
steering configuration, use these source references:

- [Header/data split](https://github.com/NVIDIA/daqiri/blob/main/examples/raw_hds_bench.cpp)
- [Hardware sequence reorder YAML](https://github.com/NVIDIA/daqiri/blob/main/examples/daqiri_bench_raw_tx_rx_reorder_seq_1024.yaml)
  and [mlx5 programmable parser setup](../tutorials/system_configuration.md#enable-programmable-flex-parsing)
- [Sequence reorder](https://github.com/NVIDIA/daqiri/blob/main/examples/raw_reorder_seq_bench.cpp)
  and [reorder with quantization](https://github.com/NVIDIA/daqiri/blob/main/examples/raw_reorder_quantize_bench.cpp)
- [FFT and GEMM workloads](https://github.com/NVIDIA/daqiri/blob/main/examples/bench_workload.cu)
- [Tunnel and VLAN configuration generation](../config-generation.md#generate-a-raw-ethernet-pair)

### Runtime named endpoints example

See the [named endpoints example source](https://github.com/NVIDIA/daqiri/blob/main/examples/named_endpoints_example.cpp)
and its [YAML](https://github.com/NVIDIA/daqiri/blob/main/examples/daqiri_example_named_endpoints_tx_rx.yaml)
for runtime registration and sends with inline headers.

## Flow programming smoke test

Raw Ethernet flow rules are programmed into the NIC during `daqiri_init()`. Software loopback
(`loopback: "sw"`) skips NIC init entirely, so it is a build/runtime smoke test only, not a
flow programming test.

| Step | Command / action | Expected |
|------|------------------|----------|
| Build smoke | `daqiri_perftest bw --transport raw --engine dpdk --topology sw-loopback --seconds 5` | Init succeeds, no NIC flows created |
| Cable-free NIC flow smoke | `daqiri_perftest bw --transport raw --engine ibverbs --topology hw-loopback --interface eth1 --seconds 5` | TX and RX complete through one mlx5 port; physical-link counters remain flat |
| Cabled NIC flow smoke | [Cabled perftest command](#run-the-loopback-test) | RX queues receive packets and the directional PHY counters advance |
| Dynamic RX flow config | `daqiri_example_dynamic_rx_flow.yaml` with `daqiri_example_dynamic_rx_flow` | Starts with `flow_isolation: true` and no `rx.flows`, drops unmatched traffic, tests scalar queue rules, then varies UDP source ports and verifies one `[0, 1]` RSS rule reaches both queues with the expected flow ID and tolerance |
| Dynamic resource lifecycle | Any ibverbs config with an RX queue and a single-region TX queue plus `daqiri_example_dynamic_resource` | Initializes without RX queues, creates the first RX queue, repeatedly adds and removes its steering flow, adds a TX queue, then drains and removes the queues and owned regions |
| Bad queue target | Copy `daqiri_bench_raw_tx_rx.yaml`; try `flows[0].action.id: 99`, `ids: []`, duplicate/unknown IDs, or both `id` and `ids` | Fails validation before NIC initialization |
| Static RSS flow | Change a standard IPv4/UDP flow action to `{type: queue, ids: [0, 1]}` and generate many distinct five tuples | Both queues receive packets; an unchanged tuple remains on one queue. Validate per-queue rates with `mlnx_perf` |
| Mixed flows (optional) | On one interface, add two of the three flow classes (standard UDP/IP, flex-item (see `rx.flex_items`), or eCPRI (`match.ecpri`)) in the [configuration reference](../api-reference/configuration.md) | Fails in `validate_config()` with `mixes standard (UDP/IP), flex-item and/or eCPRI` |
| eCPRI flow (optional) | On a cabled NIC, add a flow with `match: { ecpri: { msg_type: 0, pc_id: 1 } }` (see the [configuration reference](../api-reference/configuration.md)) | Init succeeds. eCPRI-over-Ethernet (EtherType 0xAEFE) frames matching the message type and pc_id steer to the flow's queue |

## Cap the transmit rate with packet pacing

For raw ibverbs bandwidth, pass `--pacing-gbps` on supported mlx5 hardware.
The requested cap applies to each TX queue. Check the resolved pacing and the
stable NIC counter samples separately from the application payload rate.

```bash
sudo "$(command -v daqiri_perftest)" bw --transport raw --engine ibverbs \
  --topology hw-loopback --interface eth1 --packet-size 1024 --pacing-gbps 10
```

See the [pacing example YAML](https://github.com/NVIDIA/daqiri/blob/main/examples/daqiri_bench_raw_tx_rx_pacing.yaml)
for the application's `pacing_mbps` TX queue setting.

## Watch live OpenTelemetry metrics in Grafana

The [Grafana integration example](https://github.com/NVIDIA/daqiri/tree/main/examples/grafana)
shows how to expose DAQIRI OpenTelemetry counters to Prometheus and Grafana.

!!! warning "Check flow control before trusting a throughput number"

    If the measured rate plateaus well below line rate with **zero** drops, suspect 802.3x pause before you suspect the transmitter. A paused link idles instead of dropping, so nothing in the counter set above distinguishes it from a sender that cannot go faster.

    DAQIRI reports this itself. Pause is not exposed through DPDK's xstats, so the raw engines read it from the kernel netdev: a warning at init when pause is enabled on a port, and the `rx_pause_ctrl_phy` / `tx_pause_ctrl_phy` frames exchanged **during that run** alongside the shutdown stats dump.

    ```log
    [WARN] Flow control: port 0 (ens15f0np0) has 802.3x pause enabled (rx on, tx on). A paused
    link idles instead of dropping, so this can prevent achieving higher rates ...
          rx_pause_ctrl_phy:            34293
          tx_pause_ctrl_phy:            0
    [WARN] Flow control: port 0 (ens15f0np0) exchanged 34293 pause frames during this run
    (received 34293, sent 0), so the link spent time paused ... The link partner asserted
    pause, throttling this port's transmit. ...
    ```

    `rx_pause_ctrl_phy` counts frames **received**, so it is the peer throttling this port's transmit. `tx_pause_ctrl_phy` counts frames **sent**, so it points at this host's receive path. Because these are per-run deltas, a non-zero value means flow control throttled *this* measurement.

    Pause frames are not automatically a misconfiguration: shallow-buffer peers can use them as intended backpressure. Establish which end is asserting pause, and whether the peer can absorb line rate at all, before disabling it. To check a host before running anything, use `sudo ./python/tune_system.py --check pause`; see [Step 10 of System Configuration](../tutorials/system_configuration.md#step-10-disable-ethernet-flow-control-pause) for disablement guidance.

??? tip "Troubleshooting"

    ??? failure "Cannot create HWS action since HWS is not supported"

        Example error:

        ```log
        mlx5_net: [mlx5dr_action_create_generic_bulk]: Cannot create HWS action since HWS is not supported
        mlx5_net: Failed to start port 0 0005:03:00.0: fail to configure port
        [CRITICAL] Cannot start device err=-95, port=0
        ```

        Raw Ethernet (DPDK-backed) uses Hardware Steering (HWS) via the `dv_flow_en=2` mlx5 device argument. HWS requires compatible versions of both the NIC firmware and the host's MLNX_OFED kernel modules. Per the [DPDK mlx5 documentation](https://doc.dpdk.org/guides/nics/mlx5.html), the minimum requirements are ConnectX-6 Dx or later with firmware `xx.35.1012`+, but the host's OFED/kernel driver must also support the HWS features expected by the DPDK version in use.

        Check your OFED and firmware versions:

        ```bash
        cat /sys/module/mlx5_core/version   # Host OFED kernel module version
        ethtool -i <interface_name> | grep firmware  # NIC firmware version
        ```

        To resolve, update your NIC firmware and OFED drivers, or contact the DAQIRI team for guidance on compatible version combinations.

    ??? failure "EAL: failed to parse device"

        Check that the selected netdevs resolve to the expected PCI addresses in the `--dry-run` output.

    ??? failure "Invalid MAC address format"

        Check the peer's Ethernet address passed to `--peer-mac` in a paired raw run.

    ??? failure "mlx5_common: Fail to create MR for address [...] Could not DMA map EXT memory"

        Example error:

        ```log
        mlx5_common: Fail to create MR for address (0xffff2fc00000)
        mlx5_common: Device 0005:03:00.0 unable to DMA map
        [critical] [adv_network_dpdk_mgr.cpp:188] Could not DMA map EXT memory: -1 err=Invalid argument
        [critical] [adv_network_dpdk_mgr.cpp:430] Failed to map MRs
        ```

        Check the [GPUDirect setup](../tutorials/system_configuration.md#enable-gpudirect) for your
        deployment. Some host builds use `nvidia-peermem`; the container path uses
        dma-buf support from the patched DPDK build.

    ??? failure "EAL: Couldn't get fd on hugepage file [..] error allocating rte services array"

        Example error:

        ```log
        EAL: get_seg_fd(): open '/mnt/huge/nwlrbbmqbhmap_0' failed: Permission denied
        EAL: Couldn't get fd on hugepage file
        EAL: error allocating rte services array
        EAL: FATAL: rte_service_init() failed
        EAL: rte_service_init() failed
        ```

        Ensure you run as root, using `sudo`.

    ??? failure "EAL: Cannot get hugepage information."

        ```log
        EAL: x hugepages of size x reserved, no mounted hugetlbfs found for that size
        ```

        Ensure your [hugepages are mounted](../tutorials/system_configuration.md#step-4-enable-huge-pages).

        ```log
        EAL: No free x kB hugepages reported on node 0
        ```

        Reachable only when the in-process preflight is bypassed (e.g. running an older binary against a host with hugepages reserved but not mounted). Mount per [System Configuration: Step 4](../tutorials/system_configuration.md#step-4-enable-huge-pages) and re-run.

    ??? failure "Stale `<file-prefix>map_*` files in /dev/hugepages after a SIGKILL"

        Init- and shutdown-path cleanup is automatic. Files only leak if the process is `SIGKILL`ed (OOM, container hard-stop). Symptom: `HugePages_Free: 0` with no bench running.

        ```bash
        pgrep -af daqiri_bench   # confirm nothing is running
        sudo rm -f /dev/hugepages/*map_* /mnt/huge/*map_*
        ```

    ??? failure "Could not allocate x MB of GPU memory [...] Failed to allocate GPU memory"

        Check your GPU utilization:

        ```bash
        nvidia-smi pmon -c 1
        ```

        You might need to kill some of the listed processes to free up GPU VRAM.
