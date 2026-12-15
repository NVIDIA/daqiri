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
[Single-host loopback measurements](#single-host-loopback-benchmarks) use the cabled benchmark recipe.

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

### Loopback setup

| Component | Detail |
| --------- | ------ |
| Platform | NVIDIA DGX Spark with GB10 Arm CPU and GPU, 120 GiB unified memory |
| NIC | NVIDIA ConnectX-7, with two physical ports connected by one cable |
| Link and MTU | MTU 9000 for both link speeds. RoCE, TCP, and UDP used 100 GbE. Raw GPU workloads and direct echo latency used 200 GbE. |
| Host and build | Ubuntu 24.04.4 LTS, Linux 6.17 NVIDIA kernels, Release build with ibverbs enabled |
| Memory | CUDA-accessible host-pinned buffers for raw ibverbs and RoCE. Host memory for TCP and UDP. |
| Placement | Dedicated application CPUs and, for indirect polling, dedicated poller CPUs. Direct echo pinned the initiator and responder to distinct isolated CPUs and used functions on the same PCIe root. |
| Transport setup | Raw interfaces stayed in the calling namespace. RoCE, TCP, and UDP used separate namespaces to force traffic over the cable. |
| Raw bandwidth | Ethernet pause enabled in both directions for raw bandwidth and disabled for IP bandwidth. Raw bandwidth used a 4,096-byte PCIe MRRS. One-way raw bandwidth uses one queue pair. Bidirectional tests use one or two queue pairs per port and sum both traffic directions. |

Throughput is the median of three repeats. App rates count L2 frame bytes for
raw ibverbs and payload bytes for the other transports. Raw wire rates use the
receiver's physical byte counters. The bidirectional table uses L2 frame sizes
excluding FCS. The other raw tables use UDP payload sizes.

### Reproduce the loopback tests

Follow the [cabled recipe setup](perftest.md#run-a-cabled-benchmark-recipe) to
configure the cable, namespaces, and local setup file. Use the link speed in
the setup table for the results you want to reproduce.

```bash
sudo python3 scripts/run_benchmark_harness.py \
  --recipe benchmarks/recipes/dgx-spark-cabled.yaml \
  --setup "$HOME/.config/daqiri/dgx-spark-cabled.yaml" \
  --perftest ./build/daqiri_perftest --output-dir results/dgx-spark-cabled
```

The harness saves a Markdown report, resolved configurations, and per-run
evidence in the output directory. The
[previous loopback report](https://github.com/NVIDIA/daqiri/blob/e18c8d6d3e14cfa0e180ceb4f884232dbb2beb27/docs/benchmarks/performance-dgx-spark.md#single-host-loopback-benchmarks)
contains the historical results and setup.

### Raw ibverbs throughput

#### One-way throughput

| UDP payload (B) | App RX (Gb/s) | Wire RX (Gb/s) |
| --------------: | ------------: | -------------: |
| 64 | 27.91 | 29.37 |
| 256 | 91.38 | 93.99 |
| 1,024 | 94.57 | 96.39 |
| 4,096 | 100.42 | 102.18 |
| 8,192 | 100.71 | 102.54 |

The 64 B result used 100 GbE. The other one-way results used 200 GbE.

#### Bidirectional throughput

| Queue pairs per port | L2 frame (B) | Combined wire (Gb/s) | Combined app (Gb/s) |
| -------------------: | -----------: | -------------------: | ------------------: |
| 1 | 4,160 | 165.29 | 162.42 |
| 1 | 8,064 | 197.65 | 194.30 |
| 2 | 4,096 | 206.61 | 203.42 |
| 2 | 8,192 | 206.97 | 203.76 |

All four cases used a 200 GbE link and ran unpaced. Each result is the
median of three loss-free repeats.

#### Raw ibverbs with GPU workloads

| Workload on 8,192-byte UDP payloads | App RX (Gb/s) | Wire RX (Gb/s) |
| ---------------------------------- | ------------: | -------------: |
| No workload (baseline) | 100.74 | 102.60 |
| FP32 FFT, length 1,024 | 99.36 | 101.24 |
| FP32 GEMM, 1,024 × 1,024 | 100.06 | 101.90 |

Each case used three unpaced repeats, with a 2-second warmup and a 30-second
measurement window. FFT and GEMM processed 1,024 packets per input window.
All nine repeats delivered every packet after RX drain.

#### Raw ibverbs direct polling latency

| UDP payload (B) | Hardware echo latency |
| --------------: | --------------------: |
| 22 | 1.643 / 1.801 / 2.083 |
| 86 | 1.691 / 1.843 / 2.131 |
| 214 | 2.241 / 2.309 / 2.855 |
| 470 | 2.335 / 2.397 / 2.965 |
| 982 | 2.441 / 2.507 / 3.163 |

Values are p0 / p50 / p99 in µs, pooled across 30,000 measured probes per
size. Hardware echo measures from the request TX completion to the reply RX
hardware timestamp on the initiator. All probes completed without timeouts.

### RoCE throughput

| Payload | App RX (Gb/s) | Wire RX (Gb/s) |
| ------: | ------------: | -------------: |
| 4 KiB | 76.28 | 78.58 |
| 8 KiB | 96.22 | 98.90 |
| 64 KiB | 96.36 | 99.08 |
| 1 MiB | 95.61 | 98.12 |
| 8,000,000 B | 96.50 | 99.00 |
| 8 MiB | 95.22 | 97.74 |

### TCP throughput

| Payload | 1 pair app RX (Gb/s) | 2 pairs app RX (Gb/s) | 4 pairs app RX (Gb/s) |
| -----------: | -------------------: | --------------------: | --------------------: |
| 1,000 B | 13.36 | 22.28 | 27.38 |
| 8,000 B | 44.15 | 80.09 | 96.50 |
| 1 MiB | 52.86 | 92.83 | 97.49 |

### UDP throughput

| Payload | 1 pair app RX (Gb/s) | 2 pairs app RX (Gb/s) | 4 pairs app RX (Gb/s) |
| -----------: | -------------------: | --------------------: | --------------------: |
| 1,000 B | 8.09 | 14.92 | 16.00\* |
| 8,000 B | 23.00\* | 44.00\* | 68.00\* |

\* The value is delivered throughput from a paced run with zero packet loss
in all three repeats. Unmarked values came from unpaced runs.
