---
hide:
  - navigation
---

# Benchmarking

Use [DAQIRI perftest](perftest.md) to measure bandwidth and latency across raw
Ethernet, RoCE, TCP, and UDP. Select the transport and topology on the command
line and perftest generates and validates the DAQIRI configuration.

<div class="img-visual-frame" markdown="1">
![DAQIRI stream type decision tree](../images/stream-type-decision-tree.svg){ #dt-thumb }
</div>

<div id="dt-overlay" style="display:none;position:fixed;top:0;left:0;right:0;bottom:0;z-index:9999;background:rgba(0,0,0,.82);align-items:center;justify-content:center;padding:1.5rem;cursor:zoom-out;"><img id="dt-overlay-img" alt="DAQIRI stream type decision tree" style="max-width:90vw;max-height:90vh;border-radius:8px;box-shadow:0 4px 32px rgba(0,0,0,.5);"/></div>

## Choose a stream type

| Stream | Perftest options | Guide |
|---|---|---|
| Linux TCP | `--transport tcp` | [TCP and UDP](socket_benchmarking.md#run-the-linux-socket-benchmark) |
| Linux UDP | `--transport udp` | [TCP and UDP](socket_benchmarking.md#run-the-linux-socket-benchmark) |
| RoCE RC SEND | `--transport roce` | [RoCE/RDMA](socket_benchmarking.md#run-the-rdma-roce-benchmark) |
| Raw Ethernet with ibverbs | `--transport raw --engine ibverbs` | [Raw Ethernet](raw_benchmarking.md) |
| Raw Ethernet with DPDK | `--transport raw --engine dpdk` | [Raw Ethernet](raw_benchmarking.md) |

For the experimental PCIe stream, see the [PCIe software-loopback example and
device protocol](pcie_benchmarking.md). Perftest currently supports network
transports.

## Common benchmark workflow

Label the path before comparing benchmark results. A physical cross-host run,
a two-port cabled loopback, NIC hardware loopback, and namespace or software
loopback exercise different parts of the system and are not interchangeable.
For cabled runs, advancing directional PHY counters prove that traffic crossed
the intended link. For NIC hardware loopback, `vport_loopback_bytes` advances
while the PHY counters remain flat.

1. [Build perftest](perftest.md#build-perftest) with the engines you plan to test.
   The targeted build compiles the perftest worker, config validator, and their
   library dependencies.
2. Choose the test topology and run the perftest command with `--dry-run` to
   check CPU placement, queues, memory regions, and endpoint addresses before
   starting traffic. Use separate client and server network namespaces when
   benchmarking a same-host IP path over a cable.
3. Prove the direction with hardware counters before trusting bandwidth numbers. For one-way client-to-server tests, the important counters are the client-side `tx_packets_phy` / `tx_bytes_phy` and the server-side `rx_packets_phy` / `rx_bytes_phy`.

4. Run `daqiri_perftest bw` or `daqiri_perftest lat` and a known baseline such as `iperf3` or `ib_send_bw` with the same namespace, interface, and message-size assumptions.

5. Monitor line rate with NIC counters or `mlnx_perf`; application-side byte counts are useful, but hardware counters answer whether packets actually reached the physical path.

For a result you intend to compare or publish, also record the DAQIRI commit
and build, hardware and link setup, exact config, CPU placement, message size,
queue count, requested rate, and measured duration. Run for at least 10 seconds,
exclude partial startup and shutdown samples, and check application delivery
together with the transport-specific error and drop counters described on the
pages below.

## Page map

- [Socket and RDMA Benchmarking](socket_benchmarking.md) covers Linux TCP/UDP and RoCE/RDMA runs with matching client/server namespace setup.
- [Raw Ethernet Benchmarking](raw_benchmarking.md) covers DPDK and ibverbs perftest runs, including software loopback, NIC loopback, and cabled tests.
- [Performance: IGX Thor](performance-igx-thor.md) reports 200 GbE cabled-loopback DPDK, raw ibverbs, RoCE, TCP, UDP, and GPU-workload measurements.
- [Performance: DGX Spark](performance-dgx-spark.md) reports cross-host and single-host cabled-loopback measurements on DGX Spark.
- [Understanding the Configuration File](../tutorials/configuration-walkthrough.md) explains the YAML fields once you have selected the stream type and example config.
