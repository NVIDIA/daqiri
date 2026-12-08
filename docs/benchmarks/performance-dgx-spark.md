---
hide:
  - navigation
---

# Performance: DGX Spark

This report covers DAQIRI receive performance in two configurations.
[Cross-host measurements](#cross-host-benchmarks) include [I/O throughput](#raw-ethernet-gpudirect-ibverbs-throughput-by-payload-size),
[I/O with GPU workloads](#two-link-receive-throughput-with-gpu-workloads), and
[I/O with ResNet inference](#end-to-end-resnet-inference-throughput).
[Single-host wire-loopback diagnostics](#single-host-loopback-benchmarks) cover I/O only.
The 200 GbE loopback measurements use [DAQIRI perftest](perftest.md). The
transport setup and validation checks are described in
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
| Raw Ethernet / GPUDirect (DPDK) | 8 KB | 1 queue/link | 197.2 |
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
`130ada2`. Each measurement ran for 12 seconds after 2 seconds of warmup.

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

#### Bidirectional throughput

Raw ibverbs sustained **205.8 Gbps combined wire throughput** and delivered
**203.1 Gbps combined to the application** with 8192 B frames and two TX queues
and two RX queues per port. Both ports transmitted and received simultaneously.
Matching TX and peer RX PHY packet counts verified that traffic crossed the
cable in both directions. Application receive counts, including drain, matched
submissions.

Combined wire throughput sums the median `rx_bytes_phy` rates on the two
ports, counting each direction's traffic once. Combined application throughput
sums the application receive rates across both ports.

The baseline used host-pinned buffers, a batch of 256, one TX and one RX queue
on each port, and separate application, TX poller, and RX poller cores. The
PCIe maximum read request size (MRRS) was 512 B at baseline. A second run
used the [DGX Spark 4096 B MRRS setting](../tutorials/system_configuration.md#step-3-maximize-the-nics-mrrs-via-a-systemd-unit)
on the two test functions. The two-queue cases used the same 4096 B MRRS
setting, with one TX poller and one RX poller per port and separate
application cores per queue pair.

| Engine | Queue pairs per port | Frame (B) | MRRS (B) | Combined wire (Gbps) | Combined app (Gbps) |
| ------ | -------------------: | --------: | -------: | -------------------: | ------------------: |
| DPDK | 1 | 4160 | 512 | 162.4 | 160.5 |
| ibverbs | 1 | 4160 | 512 | 164.0 | 162.3 |
| DPDK | 1 | 4160 | 4096 | 184.6 | 182.3 |
| ibverbs | 1 | 8064 | 4096 | 198.5 | 196.1 |
| ibverbs | 2 | 4096 | 4096 | 205.4 | 202.6 |
| ibverbs | 2 | 8192 | 4096 | **205.8** | **203.1** |

Both frame sizes cleared the target in two independent runs. Every retained
one-second sample on all four counters exceeded 100 Gbps. The table shows
the first run, which retained 11 samples per counter for 4096 B frames and
10 per counter for 8192 B frames. The repeat with 8192 B frames measured
205.7 Gbps combined on the wire and 203.1 Gbps combined at the application.

To reproduce the two-queue run, set MTU 9000 and MRRS 4096 B on the two
test ports. Add `--dry-run` first to validate the generated configuration
and CPU assignments.

```bash
sudo daqiri_perftest bw --transport raw --engine ibverbs --topology same-host \
  --client-interface enp1s0f0np0 --server-interface enP2p1s0f1np1 \
  --bidirectional --packet-sizes 4096,8192 --queues 2 --batch-size 256 \
  --master-core 0 --app-cores 5,16,6,17 --rx-cores 7,7,8,8 --tx-cores 9,9,15,15 \
  --seconds 12 --json spark-200g-bidirectional.json
```

For the application code and configuration, see the
[raw TX/RX example source](https://github.com/NVIDIA/daqiri/blob/main/examples/raw_gpudirect_bench.cpp)
and [`daqiri_bench_raw_tx_rx.yaml`](https://github.com/NVIDIA/daqiri/blob/main/examples/daqiri_bench_raw_tx_rx.yaml).

#### Unidirectional raw Ethernet throughput

Both engines used one queue per direction, indirect polling, and GPU-accessible
`host_pinned` buffers. The TX and RX pollers and application threads ran on
separate CPU cores. Perftest warned that these cores were outside the kernel
isolation mask. Both test ports had Ethernet pause enabled and their PCIe
functions reported a 512 B maximum read request size.

| Frame (B) | DPDK wire (Gbps) | DPDK app (Gbps) | ibverbs wire (Gbps) | ibverbs app (Gbps) |
| --------: | ---------------: | --------------: | ------------------: | -----------------: |
| 8064 | 103.2 | 102.0 | 90.9 | 89.9 |
| 4160 | 108.0 | 106.8 | 106.9 | 105.7 |
| 1088 | 106.1 | 104.6 | 107.0 | 105.5 |

In every raw case, the application receive count plus the separately reported
drain count matched the submitted frame count. The wire rates use 11 samples
per case.

#### Unidirectional socket and RoCE throughput

The two interfaces ran in separate network namespaces with MTU 9000. The
client used `10.250.0.1` on `enp1s0f0np0` and the server used `10.250.0.2`
on `enP2p1s0f1np1`. Run perftest with `--topology same-host`, the two addresses,
and each role's `--interface` in its own namespace. Start the server first.
Application rates count message payload bytes, summed across receive queues.

| Transport | Message | Queue pairs | Wire (Gbps) | App (Gbps) |
| --------- | ------: | ----------: | ----------: | ---------: |
| RoCE RC SEND | 8 KiB | 1 | 81.4 | 78.7 |
| RoCE RC SEND | 64 KiB | 1 | 108.5 | 105.1 |
| RoCE RC SEND | 1 MiB | 1 | 112.1 | 109.0 |
| RoCE RC SEND | 8 MiB | 1 | 112.4 | 109.2 |
| TCP | 1 MiB | 4 | 37.9 | 37.0 |
| UDP | 8 KiB | 4 | 87.5 | 31.7 |

RoCE used TX depth 128 and RX depth 32, with a direct server on CPU 6
and an indirect client with batch 32, app CPU 5, and TX poller CPU 19.
The receive and drain counts matched submissions in all four RoCE cases.

TCP and UDP used a batch of 32 with server app cores 6, 8, 15, and 17
and client app cores 5, 7, 9, and 16. TCP used 64 buffers per memory region.
The TCP application received 52,959 of 52,960 submitted messages including
drain. The unpaced UDP application received 5,813,567 of 15,390,144 submitted
datagrams including drain, a deficit of about 62%.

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
| CPU placement | Dedicated isolated CPU placement for raw/RDMA pollers and workers. Socket worker and I/O-thread placement is stated with each scaling result. |
| Transport setup | Raw/DPDK uses the physical ports directly; sockets and RoCE use a network-namespace wire loopback |

These I/O-only diagnostics isolate polling, batching, queue, and CPU-placement
effects. They are not cross-host performance claims.

#### Results summary for single-host loopback throughput

| Stream / Protocol | Message size | Receive setup | Delivered <span class="unit">Gbps</span> |
| ----------------- | -----------: | ------------- | -----------------------------------------: |
| Raw Ethernet / GPUDirect (DPDK) | 8 KB | 1 RX queue | **98.7** |
| Socket / RoCE | 8 KB | one receive queue, TX depth 512 | **96.4 ±0.1** |
| Socket / TCP | 1 MiB | 4 RX workers | **97.7 ±0.2** |
| Socket / UDP | 8 KiB | 4 RX workers | **64.7 ±0.7** |

#### Raw Ethernet / GPUDirect throughput by payload size

| Payload | App <span class="unit">Gbps</span> |
| ------- | -----------------------------------: |
| 8000 B | **98.7** |
| 4096 B | 98.5 |
| 1024 B | 97.1 |

##### Paced small-packet throughput

| Payload | Offered rate | App <span class="unit">Gbps</span> |
| ------- | -----------: | -----------------------------------: |
| 256 B | 50 Gbps | **46.1 ±0.1** |
| 64 B  | 24.5 Gbps | **20.1 ±0.1** |

Unpaced 256 B and 64 B transmission overruns the receive buffer. The paced rows
are the highest offered rates with no reported DPDK hardware-buffer discards.

##### CPU utilization at 8 KB

Batch size is 10,240 and transmission is unpaced.

| Core            | Busy% | Note                            |
| --------------- | ----: | ------------------------------- |
| Master          |  3.7% | Orchestration only, mostly idle |
| TX queue poller |  ~92% | Poll-mode busy-spin             |
| RX queue poller |  ~92% | Poll-mode busy-spin             |

The GPU is a DMA target in this test (SM and memory-controller utilization ~0%).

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
