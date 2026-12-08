---
hide:
  - navigation
---

<!--
SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
SPDX-License-Identifier: Apache-2.0

Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
-->

# PCIe / GPUDirect Benchmarking

The **experimental** PCIe stream moves batches directly between a 3rd-party device and DAQIRI-owned CUDA
device memory. Select it with `stream_type: "pcie"`. PCIe is a stream type, not
an engine: do not add `engine: "pcie"`, `engine: "dmabuf"`, or
`engine: "peermem"` to the configuration. DMA-BUF is the internal GPU-memory
registration mechanism and is not an application choice.

The repository includes a software provider for development and protocol
testing. A board-specific character driver and 3rd-party device implementation are
required for hardware operation and are not shipped by DAQIRI; an FPGA bitstream
is one example.

## Build

PCIe support is independent of the optional Ethernet engines and uses the
project's normal CUDA Toolkit 12.2-or-newer requirement. At runtime the GPU and
open NVIDIA kernel driver must support device-memory DMA-BUF export.

For a PCIe-only container image:

```bash
BASE_TARGET=base-deps DAQIRI_ENABLE_PCIE=ON DAQIRI_ENGINE="" \
  scripts/build-container.sh
```

The equivalent direct CMake build is:

```bash
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_SHARED_LIBS=ON \
  -DDAQIRI_ENABLE_PCIE=ON \
  -DDAQIRI_ENGINE=""
cmake --build build -j
```

`DAQIRI_ENABLE_PCIE=ON` builds the internal PCIe implementation and
`daqiri_bench_pcie`; it does not add a value to `DAQIRI_ENGINE` or
`EngineType`.

## Run the software loopback

The shipped loopback config needs a CUDA-capable discrete GPU but no 3rd-party device or
PCIe driver:

```bash
./build/examples/daqiri_bench_pcie \
  ./build/examples/daqiri_bench_pcie_sw_loopback.yaml \
  --seconds 10 --mode both
```

`--mode` accepts `tx`, `rx`, or `both`. `--seconds 0` runs until Ctrl-C. The
benchmark embeds a little-endian 64-bit sequence in each packet, fills the rest
with a deterministic byte pattern, and validates the received GPU buffers. Its
synchronous CUDA copies intentionally demonstrate the application ordering
contract: TX writes finish before `send_tx_burst()`, and RX reads finish before
the burst is freed.

The loopback config also holds four validated RX bursts while later completions
arrive, revalidates their original sequence and payload before release, then
frees alternating packets individually before releasing each whole burst. This
checks that application-owned slots are not overwritten and that a mixed
individual/burst free cannot return a slot twice. Its 17-packet TX bursts
deliberately differ from the 32-packet RX batch size; `timeout_us` therefore
publishes partial RX bursts too. With 256 slots, a one-second run completes many
ring wraps and TX completion/reclamation cycles.

The benchmark removes the unused direction from the parsed configuration for
`tx` or `rx` mode. Software loopback creates RX data only by copying submitted
TX data, so use `both` for its closed-loop validation; standalone `rx` is for an
external 3rd-party device source.

Software loopback pairs RX and TX queues by queue ID. In `both` mode the
benchmark requires at least one RX queue and fails if any RX queue receives
zero packets. With verification enabled, the high 16 bits of each loopback
payload's sequence field carry its source TX queue ID. RX checks this ID as
well as the payload pattern.

The final TX and RX lines report packets, bytes, bursts, backpressure, validation
errors, elapsed time, and application throughput. Software-loopback numbers
measure the mock provider and CUDA copies; they are protocol smoke-test results,
not 3rd-party device or PCIe performance measurements.

### Inject completion faults

The software provider has a private, one-shot test hook for completion
validation. Each command below is expected to mark the interface unhealthy and
make the benchmark exit nonzero:

```bash
DAQIRI_PCIE_LOOPBACK_FAULT=stale_epoch \
  ./build/examples/daqiri_bench_pcie \
  ./build/examples/daqiri_bench_pcie_sw_loopback.yaml --seconds 2 --mode both

DAQIRI_PCIE_LOOPBACK_FAULT=bad_length \
  ./build/examples/daqiri_bench_pcie \
  ./build/examples/daqiri_bench_pcie_sw_loopback.yaml --seconds 2 --mode both

DAQIRI_PCIE_LOOPBACK_FAULT=device_reset \
  ./build/examples/daqiri_bench_pcie \
  ./build/examples/daqiri_bench_pcie_sw_loopback.yaml --seconds 2 --mode both
```

These hooks are for the software provider's verification path only; they are not
DAQIRI configuration or public application APIs.

## Configure hardware

Start from the loopback YAML, remove `loopback: "sw"`, and replace
`address: "loopback"` with the 3rd-party device PCI domain/bus/device/function, for example
`0000:65:00.0`. An interface may have up to eight queues in each direction.
Queue IDs must be unique within a direction, and each queue references its own
GPU memory region:

```yaml
daqiri:
  cfg:
    version: 1
    stream_type: "pcie"
    master_core: 3

    memory_regions:
    - name: "RX_GPU"
      kind: "device"
      affinity: 0
      num_bufs: 4096
      buf_size: 1048576
    - name: "TX_GPU"
      kind: "device"
      affinity: 0
      num_bufs: 4096
      buf_size: 1048576
    - name: "RX_GPU_1"
      kind: "device"
      affinity: 0
      num_bufs: 4096
      buf_size: 1048576

    interfaces:
    - name: "pcie0"
      address: "0000:65:00.0"
      rx:
        queues:
        - name: "rx0"
          id: 0
          cpu_core: 8
          batch_size: 32
          timeout_us: 100
          memory_regions: ["RX_GPU"]
        - name: "rx1"
          id: 1
          cpu_core: 10
          batch_size: 32
          timeout_us: 100
          memory_regions: ["RX_GPU_1"]
      tx:
        queues:
        - name: "tx0"
          id: 0
          cpu_core: 9
          batch_size: 32
          memory_regions: ["TX_GPU"]
```

Each queue must reference one distinct, DAQIRI-owned `device` memory region.
PCIe initialization rejects external memory bindings even for regions declared
with `owned: true`.
Regions cannot be shared between queues, directions, or interfaces. Multiple
queues provide independent DMA pipelines and separate destination/source memory
regions; queue selection is performed by the application API and never by a
flow rule. PCIe v1 does not support host memory, multiple segments/HDS, flow
rules, reorder plans, timestamps, offloads, pacing, accurate send, or
socket/RoCE blocks. Static use of one of those features fails initialization;
corresponding runtime-only APIs return `Status::NOT_SUPPORTED`.

### Test with BlueField-3 PCIe emulation

BlueField-3 can present a DOCA DevEmu Generic PCIe function to the host to
exercise DAQIRI’s experimental PCIe stream using the same DMA-BUF, queue-ring, and completion contract as a physical
endpoint. This test requires a separately supplied Linux host driver and DPU
controller that implement the [DAQIRI PCIe protocol](../api-reference/pcie-protocol.md).

1. Put BlueField-3 in DPU mode and enable `PCI_SWITCH_EMULATION_ENABLE=1`.
   Follow the DOCA instructions for compatible firmware, the system-level
   reset, and the host's PCIe hot-plug settings. Confirm the GPU and emulated
   function have a peer-DMA path.
   [NVIDIA DOCA DevEmu PCI setup](https://docs.nvidia.com/doca/sdk/doca-devemu-pci.pdf#page=4)
2. Start the DPU controller, hot-plug its Generic PCIe function, and bind the
   host driver to that function. Identify the function's host BDF with
   `lspci -D`. Confirm the driver exposes its DAQIRI character device and can
   import the CUDA DMA-BUF into the function's DMA address space.
3. Copy `examples/daqiri_bench_pcie_sw_loopback.yaml` to a local
   `pcie-hardware.yaml`. Remove `loopback: "sw"` and replace
   `address: "loopback"` with the emulated function's BDF or the explicit
   `/dev/…` path. For the first run, keep `rx0` and `tx0` and remove
   `rx1`, `tx1`, and their two `_1` memory regions. Set each remaining
   device region's `affinity` to the GPU's CUDA ordinal, choose available
   queue CPU cores, and use a payload size supported by the controller.

Run the two DMA directions independently with the existing benchmark:

```bash
./build/examples/daqiri_bench_pcie pcie-hardware.yaml --seconds 10 --mode rx --verify true
./build/examples/daqiri_bench_pcie pcie-hardware.yaml --seconds 10 --mode tx --verify true
```

- **RX (DPU to GPU).** The controller fills posted slots and completes them
  after the GPU writes are visible. For `--verify true`, it must write exactly
  `pcie_bench.payload_size` bytes per slot. Encode a little-endian 64-bit
  sequence in the first eight bytes, then use `(sequence + 17 * offset) & 0xff`
  for each remaining byte, where `offset` is relative to the start of the
  payload. The benchmark also rechecks held RX bursts before returning their
  slots.
- **TX (GPU to DPU).** The benchmark fills GPU slots with that same pattern.
  Confirm the controller receives and validates those bytes in DPU memory
  and returns each TX completion after all reads for the slot have finished.
  Check the controller's completion count as well as the host benchmark's
  submission count.

Require nonzero traffic, successful direct peer DMA, and zero validation or
provider errors before measuring throughput. For a transport-only run, repeat
with `--verify false` to skip the benchmark's payload initialization and
inspection. Confirm the device quiesces before tearing down its mappings.

## Buffer ownership and CUDA ordering

The 3rd-party device and application must never access the same slot concurrently.
RX frees return slots to the RX worker, which republishes credits in queue-local
batches with one doorbell per published batch.

- RX ownership is free → 3rd-party device-owned → completed → application-owned → free.
  DAQIRI returns the slot to the 3rd-party device only after `free_packet()` or an RX
  packet/burst free helper. Finish every CUDA kernel or copy that reads an RX
  pointer before that call.
- TX ownership is free → application-owned → 3rd-party device-owned → free. Finish every
  CUDA kernel or copy that writes a TX pointer before `send_tx_burst()`.
  `send_tx_burst()` transfers ownership on `SUCCESS`; a 3rd-party device TX completion
  returns the slot only after every PCIe read has completed.
- Do not run a persistent kernel against slots that may be owned by the 3rd-party device.
  CUDA stream ordering alone is not a substitute for completing work at the
  ownership boundary.

DAQIRI sets `CU_POINTER_ATTRIBUTE_SYNC_MEMOPS` on exported allocations. After an
RX completion it also applies the CUDA GPUDirect write-visibility operation when
the platform's native ordering is insufficient, before publishing the burst to
the application. Initialization fails when the platform can provide neither
native ordering nor a supported host flush.

The 3rd-party device has a separate responsibility: an RX completion must be published only
after all payload writes have reached GPU memory, and a TX completion only after
all reads have returned. Firmware must use a real DMA fence and must not allow a
completion write to pass payload traffic through PCIe Relaxed Ordering.

## Driver and 3rd-party device protocol

Use the [PCIe implementation guide](../api-reference/pcie-protocol.md) for the
driver ioctls, shared-memory layouts, DMA ordering, and endpoint bring-up steps.

## Hardware readiness checklist

- The GPU, 3rd-party device, and PCIe fabric support peer-to-peer transactions and the
  topology keeps them under the same root complex where possible.
- IOMMU translation is disabled for the peer path or configured for identity /
  pass-through mappings supported by the driver.
- GPU BAR1 is large enough for all registered regions, including allocation
  alignment overhead.
- The board driver implements the published DAQIRI UAPI and safely handles the
  complete DMA-BUF scatter/gather mapping.
- The trusted 3rd-party device firmware or bitstream implements ring
  backpressure, epoch/sequence
  validation, length bounds, and the required DMA fences.

See [System Configuration](../tutorials/system_configuration.md)
for host checks and the
[NVIDIA GPUDirect RDMA guide](https://docs.nvidia.com/cuda/gpudirect-rdma/)
for platform ordering and BAR1 background.

**Previous:** [Benchmarking Overview](index.md)<br>
**Next:** [Socket and RDMA Benchmarking](socket_benchmarking.md)
