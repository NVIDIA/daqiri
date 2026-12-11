---
hide:
  - navigation
---

# Performance: DGX Spark

Before benchmarking, tune the system using the
[DGX Spark profile in the System Configuration guide](../tutorials/system_configuration.md#dgx-spark-profile).
Verify that the PCIe Maximum Read Request Size (MRRS) is 4096 B on both test
functions before starting DAQIRI perftest.

This report covers DAQIRI receive performance in two configurations.
[Cross-host measurements](#cross-host-benchmarks) include [I/O throughput](#raw-ethernet-gpudirect-ibverbs-throughput-by-payload-size),
[I/O with GPU workloads](#two-link-receive-throughput-with-gpu-workloads), and
[I/O with ResNet inference](#end-to-end-resnet-inference-throughput).
[Single-host wire-loopback diagnostics](#single-host-loopback-benchmarks) cover I/O only.
The 200 GbE loopback measurements use [DAQIRI perftest](perftest.md).
The [100 GbE recipe results](#100-gbe-cabled-bandwidth-recipe) use the
cabled benchmark harness. The transport setup and validation checks are described in
[Raw Ethernet Benchmarking](raw_benchmarking.md) and
[Socket and RDMA Benchmarking](socket_benchmarking.md).

## Cross-host benchmarks

### Cross-host setup

| Component | Detail |
| --------- | ------ |
| Platform | NVIDIA DGX Spark (receiver) |
| Data source | Another DGX Spark for these measurements. The report is about receiver performance; another source may be used when it can sustain the required offered load. |
| CPU | NVIDIA GB10 Armv9: 10 Cortex-X925 performance cores + 10 Cortex-A725 efficiency cores |
| GPU and memory | NVIDIA GB10 GPU; 120 GiB unified memory per host |
| NIC | NVIDIA ConnectX-7; two 100 GbE Ethernet ports per host |
| NIC firmware | 28.45.4028 |
| NIC attachment | Two independently attached NIC connections are used for the two-link 200 GbE tests |
| Network | Direct one- and two-link 100 GbE cross-host tests; MTU 9000 |
| Host software | Ubuntu 24.04.4 LTS; Linux 6.17.0-1014-nvidia |
| GPU software | NVIDIA driver 580.142; CUDA Toolkit 13.1.0 in the benchmark container |
| DAQIRI build | Release; `DAQIRI_ENGINE="dpdk ibverbs"`; `DAQIRI_BUILD_APPLICATIONS=ON` when running the inference pipeline |
| CPU placement | For raw ibverbs, one CPU core polls both RX queues (one per link). Socket worker and I/O-thread placement is stated with each scaling result. |

For raw Ethernet, App counts payload plus the 64 B header; Wire counts what the
RX NIC received, including FCS. Other transport rates count payload only.
For each accepted cross-host repetition, the receiver was ready before the
30-second sender window, stable `mlnx_perf` samples were retained, and
directional PHY deltas were checked. Application delivery and
the relevant UDP/kernel, NIC, raw-queue, or RDMA completion errors were checked
for loss. All reported results are loss-free. Unless noted below, each result
is the average of three independent samples.

### Results summary for two-link receive throughput

| Stream / Protocol | Message size | Receive setup | Delivered <span class="unit">Gbps</span> |
| ----------------- | -----------: | ------------- | -------------: |
| Raw Ethernet / GPUDirect (ibverbs) | 8000 B payload | 1 RX queue/link | 199.0 |
| Socket / RoCE (RC SEND) | 8 MB | 1 RX queue/link | **194.5 ±0.1** |
| Socket / TCP | 1 MiB | 4 RX cores/link | 174 ±1 |
| Socket / UDP (paced) | 8 KB | 4 pairs/link; 8 pinned CPUs/link | 96 |

### Raw Ethernet / GPUDirect (ibverbs) throughput by payload size

| Payload | Wire <span class="unit">Gbps</span> | App <span class="unit">Gbps</span> | Mpps |
| ------- | --------: | -------: | ---: |
| 8000 B | **199.1** | **199.0** | 3.1 |
| 4096 B | 198.8 | 198.6 | 6.0 |
| 1024 B | 194.9 | 194.2 | 22.3 |
| 256 B  | 114.9 | 113.4 | 44.3 |
| 64 B   | 52.9 | 51.3 | 50.1 |

### RoCE RC SEND throughput by message size

| Message size | App <span class="unit">Gbps</span> |
| ------------ | -------: |
| 8 MB | **194.5 ±0.1** |
| 1 MB | 194.2 ±0.5 |
| 8 KB | 171.1 ±0.5 |
| 4 KB | 67 ±6 |

### TCP receive throughput

#### Single-core, one-link throughput by message size

| Message size | App <span class="unit">Gbps</span> |
| ------------ | -------: |
| 1 MiB  | **56** |
| 8000 B | 53 |
| 1000 B | 18 |

#### Multi-core, two-link throughput by worker count at 1 MiB

| Rx workers | Rx workers per link | App <span class="unit">Gbps</span> |
| ---------: | ------------------: | -------: |
| 2 | 1 | 111 ±7 |
| 4 | 2 | 157 ±2 |
| 8 | 4 | **174 ±1** |

### UDP receive throughput

#### Single-core, one-link throughput by message size

| Message size | App <span class="unit">Gbps</span> |
| ------------ | -------: |
| 8000 B  | **25** |
| 65507 B | 15 |
| 1000 B  | 4 |

#### Multi-core, two-link throughput by pair count at 8 KB

| Pairs | Pinned CPUs / host (I/O + worker) | Pairs / link | Pacer target / flow (<span class="unit">Gbps</span>) | App <span class="unit">Gbps</span> |
| ----: | ----------------------------------: | -----------: | ------------------------------------------------------: | -------: |
| 2 | 4 (2 + 2) | 1 | 25 | **50** |
| 4 | 8 (4 + 4) | 2 | 20 | **80** |
| 8 | 16 (8 + 8) | 4 | 12 | **96** |

For UDP scaling, every pair has a receive-I/O thread and an application worker;
the table counts both. Keep each pair on separate CPUs in one cluster and
distribute pairs evenly across the two links.

### Two-link receive throughput with GPU workloads

Each workload runs once per ~8 MB received-data window after DAQIRI assembles it
into a contiguous GPU buffer. This table reports only the raw/ibverbs results;
socket and RoCE/RDMA measurements are not included.

- **FFT** — batched FP32, length-1024 complex-to-complex forward transforms.
- **GEMM** — FP32 1024×1024 matrix multiply (2.15 GFLOP; 4 MB input).

ibverbs uses 8 KB packets and an approximately 8 MB working set per workload
invocation.

| Workload | ibverbs app payload <span class="unit">Gb/s</span> |
| -------- | ------------------------------------------------: |
| none (baseline) | 197.4<sup>†</sup> |
| FFT             | 197.4<sup>†</sup> |
| GEMM (FP32)     | 197.4<sup>†</sup> |

`†` Preliminary: one accepted 30 s sample per cell; two further repetitions are
required for a mean.

### End-to-end ResNet inference throughput

The [ResNet pipeline](../tutorials/daqiri-resnet-inference.md) receives CIFAR-10
images, reassembles and converts them on the GPU, then runs TensorRT FP16
inference. The results cover ResNet-18 through ResNet-152.

```mermaid
flowchart LR
  TX["TX host<br/>CIFAR-10 int8 frames"] -->|"direct Ethernet"| N["RX host NIC DMA"]
  N --> R["RX buffers (host_pinned,<br/>GPU-accessible)"]
  R --> K["DAQIRI reorder kernel:<br/>reassemble + int8 to fp16"]
  K -->|"REORDERED burst + CUDA event"| Q["SPSC ring"]
  Q --> T["TensorRT FP16<br/>ResNet (18-152)"]
  T --> F["feature vectors"]
```

Each image is 224×224×3 signed int8 (150,528 B), sent as 128 frames. The GPU
reorder kernel reassembles and converts the input to FP16 for TensorRT.

Batch size is 32 and TensorRT uses FP16. Each row reports the highest accepted
offered rate for that model.

| Model | img/s | p50 / p99 ms per batch | Delivered payload <span class="unit">Gbps</span> |
| ----- | ----: | ---------------------: | -----------------------------------------------: |
| ResNet-18  | **11,833** | 2.6 / 3.1 | 14.3 |
| ResNet-34  | 7,174  | 4.4 / 4.9 | 8.6 |
| ResNet-50  | 3,550  | 8.6 / 9.5 | 4.3 |
| ResNet-101 | 2,367  | 13.3 / 14.2 | 2.9 |
| ResNet-152 | 1,590  | 18.4 / 19.5 | 1.9 |

## Single-host loopback benchmarks

### 200 GbE cabled loopback

#### Bidirectional throughput

| Queue pairs per port | Frame (B) | Combined wire (Gbps) | Combined app (Gbps) |
| -------------------: | --------: | -------------------: | ------------------: |
| 1 | 4160 | 167.1 | 165.3 |
| 1 | 8064 | 198.5 | 196.1 |
| 2 | 4096 | 205.4 | 202.6 |
| 2 | 8192 | **205.8** | **203.1** |

Both ports transmitted and received simultaneously using raw ibverbs.
Matching TX and peer RX PHY packet counts verified that traffic crossed
the cable in both directions. Application receive counts, including drain,
matched submissions.

Combined wire throughput sums the median `rx_bytes_phy` rates on the two
ports, counting each direction's traffic once. Combined application throughput
sums the application receive rates across both ports.

Both two-queue cases cleared the target in two independent runs. Every
retained one-second sample on all four counters exceeded 100 Gbps in those
cases. The table shows the first run, which retained 11 samples per counter
for 4096 B frames and 10 per counter for 8192 B frames. The repeat with
8192 B frames measured 205.7 Gbps combined on the wire and 203.1 Gbps
combined at the application.

#### Raw loopback setup

The benchmark used one DGX Spark and a cable between two ConnectX-7 ports.
Link checks during the runs showed both interfaces up with carrier at
200 Gbps, full duplex.

| Perftest endpoint | Interface | PCI BDF | Link during run |
| ----------------- | --------- | ------- | --------------- |
| Client (TX and RX) | `enp1s0f0np0` | `0000:01:00.0` | Up, 200 Gbps, full duplex |
| Server (TX and RX) | `enP2p1s0f1np1` | `0002:01:00.1` | Up, 200 Gbps, full duplex |

The Spark ran Ubuntu 24.04.4 LTS with Linux 6.17.0-1031-nvidia, NIC firmware
28.51.1002, NVIDIA driver 610.43.02, and CUDA 13.1.80. Both NIC functions
negotiated PCIe Gen5 x4. The test used jumbo frames and a Release build of
DAQIRI 2026.11.0 with `DAQIRI_ENGINE="dpdk ibverbs"` at revision
`130ada2`. Both test functions used 4096 B MRRS. Each measurement ran for
12 seconds after 2 seconds of warmup.

Each of the two QSFP ports can negotiate 200 GbE. In this benchmark, DAQIRI
uses one PCIe function per port, with the two functions on separate host links.
A PCIe Gen5 x4 link carries about 126 Gbps per direction after line encoding
and before PCIe transaction overhead. NIC DMA reads and writes consume that
bandwidth, and PCIe transaction overhead reduces the rate available to packet
data. This limits host-memory throughput through a single function and explains
why the measured rate is just over 100 Gbps per port in each direction.
[DGX Spark ConnectX-7 topology](https://docs.nvidia.com/dgx/dgx-spark/spark-clustering.html#understand-the-connectx-7-network) ·
[PCI-SIG link rates and encoding](https://pcisig.com/sites/default/files/files/PCIe_Specification_Webinar_Rev%206_FINAL_0.pdf#page=4)

Wire rates are medians of complete one-second `mlnx_perf` samples. Perftest
reports the transmitting and receiving ports' PHY counters for each traffic
direction. App rates cover the application receive window. Raw frame sizes
and app rates include the Ethernet header and exclude FCS.

The bidirectional and unidirectional runs both used the kernel CPU
isolation mask `18-19`. The benchmark threads were pinned outside that
mask. Both ports had Ethernet pause enabled in both directions
(`RX: on`, `TX: on`) for both run types.

| Run | Application CPUs | RX poller CPUs | TX poller CPUs |
| --- | ---------------- | -------------- | -------------- |
| Bidirectional, one queue pair per port | 5, 6 | 7, 8 | 9, 15 |
| Bidirectional, two queue pairs per port | 5, 16, 6, 17 | 7, 8 | 9, 15 |
| Unidirectional | 5, 6 | 7 | 8 |

All runs used GPU-accessible `host_pinned` buffers, indirect polling, and
a batch size of 256. The two-queue runs used one TX poller and one RX
poller per port.

To reproduce the two-queue run, set MTU 9000 and MRRS 4096 B on both
test ports. Append `--dry-run` to print the generated YAML and validate
the queue, CPU, and memory assignments without sending traffic.

```bash
sudo daqiri_perftest bw --transport raw --engine ibverbs --topology same-host \
  --client-interface enp1s0f0np0 --server-interface enP2p1s0f1np1 \
  --bidirectional --packet-sizes 4096,8192 --queues 2 --batch-size 256 \
  --master-core 0 --app-cores 5,16,6,17 --rx-cores 7,7,8,8 --tx-cores 9,9,15,15 \
  --seconds 12 --json spark-200g-bidirectional.json
```

The [perftest worker](https://github.com/NVIDIA/daqiri/blob/130ada24ba6f8dcf2dba3c88f712a314c73d8a67/examples/perftest/worker.cpp)
runs the generated configuration. For example application code and YAML,
see the [raw TX/RX example source](https://github.com/NVIDIA/daqiri/blob/main/examples/raw_gpudirect_bench.cpp)
and [`daqiri_bench_raw_tx_rx.yaml`](https://github.com/NVIDIA/daqiri/blob/main/examples/daqiri_bench_raw_tx_rx.yaml).

#### Unidirectional raw Ethernet throughput

| Frame (B) | Wire (Gbps) | App (Gbps) |
| --------: | ----------: | ---------: |
| 8064 | 101.3 | 100.4 |
| 4160 | 101.8 | 100.6 |
| 1088 | 97.8 | 96.5 |

The 200 GbE raw loopback uses ibverbs through perftest. The
[previous 100 GbE report](https://github.com/NVIDIA/daqiri/blob/a4bc614f64215adb2647366623067735545cd692/docs/benchmarks/performance-dgx-spark.md#single-host-loopback-benchmarks)
has the DPDK small-packet throughput and CPU-utilization baselines.

In every raw case, the application receive count plus the separately reported
drain count matched the submitted frame count. The wire rates use 10 or 11
samples per case.

### 100 GbE cabled bandwidth recipe

The [DGX Spark cabled recipe](perftest.md#run-the-dgx-spark-cabled-bandwidth-recipe)
measures one direction over a cable between two ports on one DGX Spark.
Both ports negotiated 100 GbE and used an MTU of 9,000 bytes.
Directional PHY counters verified the cabled path in each attempt.

Rates are medians of three measurements. Raw ibverbs measured for 12 seconds
and the IP transports measured for 30 seconds, each after 2 seconds of warmup.
Raw ibverbs and RoCE used `host_pinned` buffers. TCP and UDP used host memory.
The raw run used Ethernet pause and a 4,096-byte PCIe maximum read request size
(MRRS). The IP runs used pause disabled. The UDP results are from an earlier
run of the same UDP recipe cases.

#### Raw ibverbs bandwidth by frame size

The raw sweep used one queue pair and a batch size of 256. All three unpaced
repeats were loss-free at every size. Application rates count L2 frame bytes
excluding FCS. Wire rates use the receiver's PHY byte counters.

| L2 frame (bytes) | App RX (Gb/s) | Wire RX (Gb/s) |
| ---------------: | ------------: | -------------: |
| 106 | 27.91 | 29.37 |
| 128 | 33.48 | 35.00 |
| 320 | 73.29 | 75.25 |
| 1,088 | 96.00 | 97.81 |
| 4,160 | 99.24 | 100.76 |
| 8,064 | 98.89 | 100.37 |

The 106-byte frame carries a 64-byte UDP payload. In a follow-up control with
batch size, CPU placement, and pause held fixed, raising MRRS from 512 to
4,096 bytes increased median wire RX from 98.37 to 100.37 Gb/s at 8,064 bytes
and from 98.63 to 100.76 Gb/s at 4,160 bytes.

#### RoCE bandwidth with one connection

RoCE used indirect polling and a batch size of one. The recipe matches each
direction's buffer count to its work-request depth. It includes both the
legacy runner's 8,000,000-byte message and the historical report's 8 MiB case.

| Message size | TX depth | RX depth | App RX (Gb/s) | Wire RX (Gb/s) |
| -----------: | -------: | -------: | ------------: | -------------: |
| 4 KiB | 512 | 512 | 76.28 | 78.58 |
| 8 KiB | 512 | 512 | 96.22 | 98.90 |
| 64 KiB | 128 | 512 | 96.36 | 99.08 |
| 1 MiB | 128 | 512 | 95.61 | 98.12 |
| 8,000,000 bytes | 128 | 134 | 96.50 | 99.00 |
| 8 MiB | 128 | 128 | 95.22 | 97.74 |

#### TCP bandwidth by pair count

TCP used a batch size of one and 64 buffers of 1 MiB per queue in each
direction. The table gives aggregate application RX in Gb/s.

| Message size | 1 pair | 2 pairs | 4 pairs |
| -----------: | -----: | ------: | ------: |
| 1,000 bytes | 13.36 | 22.28 | 27.38 |
| 8,000 bytes | 44.15 | 80.09 | 96.50 |
| 1 MiB | 52.86 | 92.83 | 97.49 |

#### UDP bandwidth and verified no-drop rates

The unpaced column gives aggregate application RX. The loss-free column
gives the unpaced median when all repeats were loss-free, or the median at
the highest pacing target that passed three repeats without loss and met the
requested rate within the harness tolerance.

| Message (bytes) | Pairs | Unpaced app RX (Gb/s) | Pacing target per pair (Gb/s) | Loss-free app RX (Gb/s) |
| --------------: | ----: | --------------------: | ---------------------------: | ----------------------: |
| 1,000 | 1 | 8.09 | Unpaced | 8.09 |
| 1,000 | 2 | 14.92 | Unpaced | 14.92 |
| 1,000 | 4 | 24.26 | 4 | 16.00 |
| 8,000 | 1 | 20.65 | 23 | 23.00 |
| 8,000 | 2 | 35.30 | 22 | 44.00 |
| 8,000 | 4 | 57.83 | 17 | 68.00 |

### Historical 100 GbE cabled loopback

The following setup and results are from the earlier 100 GbE example-based
measurements.

#### Single-host loopback benchmark setup

| Component | Detail |
| --------- | ------ |
| Platform | NVIDIA DGX Spark |
| Data source | The same DGX Spark acts as sender and receiver |
| CPU | NVIDIA GB10 Armv9: 10 Cortex-X925 performance cores + 10 Cortex-A725 efficiency cores |
| GPU and memory | NVIDIA GB10 GPU; 120 GiB unified memory |
| NIC | NVIDIA ConnectX-7; two 100 GbE Ethernet ports |
| NIC firmware | 28.45.4028 |
| NIC attachment | The two ports are joined by a 100 GbE cable |
| Network | Single-host wire loopback; MTU 9000 |
| Host software | Ubuntu 24.04.4 LTS; Linux 6.17.0-1014-nvidia |
| GPU software | NVIDIA driver 580.142; CUDA Toolkit 13.1.0 in the benchmark container |
| DAQIRI build | Release; `DAQIRI_ENGINE="dpdk ibverbs"` |
| CPU placement | Dedicated isolated CPUs for RDMA pollers and workers. Socket worker and I/O-thread placement is stated with each scaling result. |
| Transport setup | Sockets and RoCE use a network-namespace wire loopback |

These I/O-only diagnostics isolate polling, batching, queue, and CPU-placement
effects. They are not cross-host performance claims.

#### Results summary for single-host loopback throughput

| Stream / Protocol | Message size | Receive setup | Delivered <span class="unit">Gbps</span> |
| ----------------- | -----------: | ------------- | -----------------------------------------: |
| Socket / RoCE | 8 KB | one receive queue, TX depth 512 | **96.4 ±0.1** |
| Socket / TCP | 1 MiB | 4 RX workers | **97.7 ±0.2** |
| Socket / UDP | 8 KiB | 4 RX workers | **64.7 ±0.7** |

#### RoCE RC SEND throughput by message size

| Message size | TX depth | App <span class="unit">Gbps</span> |
| -----------: | -------: | -----------------------------------: |
| 8 MiB | 128 | 96.8 ±0.1 |
| 1 MiB | 128 | 96.5 ±0.1 |
| 64 KiB | 128 | **97.7 ±0.1** |
| 8 KiB | 512 | 96.4 ±0.1 |
| 4 KiB | 512 | 57 ±1 |

#### TCP receive throughput

##### Single-core throughput by message size

| Message size | App <span class="unit">Gbps</span> |
| ------------ | -----------------------------------: |
| 1 MiB | **53 ±4** |
| 8000 B | 49.1 ±0.3 |
| 1000 B | 13.2 ±0.1 |

##### Multi-core throughput by worker count at 1 MiB

| Rx workers | App <span class="unit">Gbps</span> |
| ---------: | -----------------------------------: |
| 1 | 49.7 ±0.5 |
| 2 | 79 ±2 |
| 4 | **97.7 ±0.2** |

#### UDP throughput by message size

| Message size | Pacer target | App <span class="unit">Gbps</span> |
| -----------: | -----------: | -----------------------------------: |
| 8000 B  | 22 Gbps | **20.6 ±0.2** |
| 1000 B  | 6 Gbps  | 5.0 ±0.1 |
| 65507 B | 15 Gbps | 15 |

##### UDP throughput by worker count at 8 KB

| RX workers | Pacer target / worker | App <span class="unit">Gbps</span> |
| ---------: | ---------------------: | -----------------------------------: |
| 1 | 22 Gbps | 20.6 ±0.2 |
| 2 | 24 Gbps | 39.3 ±0.5 |
| 4 | 18 Gbps | **64.7 ±0.7** |
