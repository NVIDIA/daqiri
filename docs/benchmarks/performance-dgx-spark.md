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
[Single-host loopback measurements](#single-host-loopback-benchmarks) record
earlier runs and link to the procedure for a new cabled sweep.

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

### Setup for the measurements below

| Component | Detail |
| --------- | ------ |
| Platform | NVIDIA DGX Spark with GB10 Arm CPU and GPU, 120 GiB unified memory |
| NIC | NVIDIA ConnectX-7, with two physical ports connected by one cable |
| Link and MTU | MTU 9000. The two cabled ports negotiated 200 GbE. |
| Host and build | Ubuntu 24.04.4 LTS, Linux 6.17 NVIDIA kernels, Release build with ibverbs enabled |
| Memory | CUDA-accessible host-pinned buffers for raw ibverbs and RoCE. Host memory for TCP and UDP. |
| Placement | TX and RX used functions on different PCIe attachments. Direct echo pinned the initiator and responder to distinct isolated CPUs. |
| Transport setup | Raw interfaces stayed in the calling namespace. RoCE, TCP, and UDP used separate namespaces to force traffic over the cable. |
| Bandwidth | Ethernet TX and RX pause were disabled. The participating PCIe functions used a 4,096-byte maximum read request size (MRRS). |

Throughput is the median of three repeats. App rates count L2 frame bytes for
raw ibverbs and payload bytes for the other transports. Link speeds are per direction.
Raw wire rates use the receiver's physical byte counters. The bidirectional
table uses L2 frame sizes excluding FCS. The other raw tables use UDP payload
sizes.

### Run a new cabled sweep

Run the DGX Spark recipe at the negotiated link speed. It covers the one-way
bandwidth and latency cases plus the four frame-size and queue-count combinations
in the bidirectional table.

Bind TX and RX to different PCIe attachments for every bandwidth case.
The recipe checks this automatically for raw ibverbs, RoCE, TCP, and UDP.
Disable global TX and RX Ethernet pause on every participating interface.
Use a local binding file and a fresh output directory for each run.
Follow the [cabled recipe setup and run commands](perftest.md#run-a-cabled-benchmark-recipe).

For the earlier two-queue raw reproduction command and historical measurements,
see the [previous loopback report](https://github.com/NVIDIA/daqiri/blob/e18c8d6d3e14cfa0e180ceb4f884232dbb2beb27/docs/benchmarks/performance-dgx-spark.md#single-host-loopback-benchmarks).

### Raw ibverbs throughput

#### One-way throughput

| UDP payload (B) | App RX (Gb/s) | Wire RX (Gb/s) |
| --------------: | ------------: | -------------: |
| 64 | 30.84\* | 32.43\* |
| 256 | 85.90\* | 88.38\* |
| 1,024 | 94.67 | 96.56 |
| 4,096 | 100.43 | 102.05 |
| 8,192 | 100.48 | 102.19 |

\* An asterisk marks throughput from a paced run with zero packet loss in all
three repeats. Unmarked results came from loss-free unpaced runs.

#### Bidirectional throughput

| Queue pairs per port | L2 frame (B) | Combined wire (Gb/s) | Combined app (Gb/s) |
| -------------------: | -----------: | -------------------: | ------------------: |
| 1 | 4,160 | 159.81 | 157.12 |
| 1 | 8,064 | 197.79 | 194.31 |
| 2 | 4,096 | 206.61 | 203.43 |
| 2 | 8,192 | 206.83 | 203.75 |

All four rows sum RX across both directions on a 200 GbE link. Each result is
the median of three loss-free unpaced repeats with Ethernet pause disabled.

#### Raw ibverbs with GPU workloads

| Workload on 8,192-byte UDP payloads | App RX (Gb/s) | Wire RX (Gb/s) |
| ---------------------------------- | ------------: | -------------: |
| No workload (baseline) | 100.68 | 102.59 |
| FP32 FFT, length 1,024 | 99.44 | 101.30 |
| FP32 GEMM, 1,024 × 1,024 | 100.23 | 102.17 |

Each case used three unpaced repeats, with a 2-second warmup and a 30-second
measurement window. FFT and GEMM processed 1,024 packets per input window.
All nine repeats delivered every packet after RX drain.

#### Raw ibverbs direct polling latency

| UDP payload (B) | Hardware echo latency |
| --------------: | --------------------: |
| 22 | 1.645 / 1.811 / 2.787 |
| 86 | 1.683 / 1.851 / 2.813 |
| 214 | 2.241 / 2.315 / 3.085 |
| 470 | 2.329 / 2.403 / 3.275 |
| 982 | 2.421 / 2.491 / 3.511 |

Values are min / p50 / p99 in µs. For each payload, the statistics use one
sorted pool of 30,000 measured hardware RTT samples across all three repeats.
The p50 is the median and the p99 uses nearest rank.
Hardware echo measures from the request TX completion to the reply RX
hardware timestamp on the initiator. All probes completed without timeouts.

### RoCE throughput

| Payload | App RX (Gb/s) | Wire RX (Gb/s) |
| ------: | ------------: | -------------: |
| 4 KiB | 60.15 | 62.03 |
| 8 KiB | 99.14 | 102.05 |
| 64 KiB | 99.98 | 103.00 |
| 1 MiB | 99.49 | 102.15 |
| 8,000,000 B | 99.27 | 101.83 |
| 8 MiB | 99.48 | 102.11 |

### TCP throughput

| Payload | 1 pair app RX (Gb/s) | 2 pairs app RX (Gb/s) | 4 pairs app RX (Gb/s) |
| -----------: | -------------------: | --------------------: | --------------------: |
| 1,000 B | 13.34 | 22.39 | 27.39 |
| 8,000 B | 46.57 | 85.38 | 100.75 |
| 1 MiB | 46.44 | 94.97 | 101.45 |

### UDP throughput

| Payload | 1 pair app RX (Gb/s) | 2 pairs app RX (Gb/s) | 4 pairs app RX (Gb/s) |
| -----------: | -------------------: | --------------------: | --------------------: |
| 1,000 B | 10.52 | 11.99\* | 12.00\* |
| 8,000 B | 47.90\* | 50.00\* | 92.00\* |

\* An asterisk marks delivered throughput from a paced run with zero packet
loss in all three repeats. Unmarked results came from unpaced runs. The
two-pair column uses a follow-up run with TX workers and RX socket I/O threads
on separate cores.
