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

# DAQIRI PCIe protocol for device implementers

DAQIRI PCIe streams and their device ABI are **experimental**. This guide describes ABI v1.1 for a board driver and a DMA-capable PCIe endpoint, such as an FPGA. The [canonical C header][abi] defines the Linux ioctls and the three shared-memory layouts. Use the [benchmark guide][benchmark] to build DAQIRI and run the software loopback.

## Host, driver, and endpoint

```mermaid
flowchart LR
    H["DAQIRI userspace"]
    D["Board driver"]
    R["Host coherent memory<br/>Per queue: work ring + completion ring"]
    F["FPGA PCIe endpoint<br/>Queue scheduler and DMA engine"]
    G["GPU device memory<br/>One fixed-slot region per queue"]
    H -->|ioctl and mmap| D
    H <-->|Work and completions| R
    D -->|DMA addresses and doorbell writes| F
    F <-->|Descriptor and counter DMA| R
    F <-->|Peer payload DMA| G
    H -->|CUDA buffer ownership| G
```

| Boundary | Contract |
| --- | --- |
| DAQIRI ↔ board driver | Versioned Linux character-device ioctls and one shared mapping for the queue rings. |
| DAQIRI ↔ endpoint | Little-endian ring entries and counters in coherent host memory. GPU memory holds opaque payload bytes. |
| Board driver ↔ endpoint | Board-defined register map, queue setup, doorbell signaling, and DMA quiescence. The driver supplies endpoint-visible DMA addresses. |

The FPGA parses the shared ring layouts. The Linux ioctl layouts stay on the host. The ABI leaves BAR offsets, endpoint register widths other than the logical doorbell value, and any board-specific queue configuration record to the driver and bitstream. Design those together. An RX queue moves data **from the endpoint to GPU memory**. A TX queue moves data **from GPU memory to the endpoint**.

### Addressing and queues

- Identify each queue by `(direction, queue_id)`. Direction is RX `0` or TX `1`. Queue IDs are 16-bit values unique within one direction. An interface can have up to eight queues per direction and up to sixteen total.
- Bind each queue to a distinct registered GPU region. Each queue gets a work ring, a completion ring, and a doorbell. Both rings use the same requested depth, the next power of two at least as large as the slot count, with a minimum of two.
- Import each region's DMA-BUF in the board driver and retain the attachment for the full DMA lifetime. The mapping must cover the registered byte range. Give the FPGA DMA addresses from that mapping, using a contiguous device-visible range when the mapping provides one or board-specific scatter/gather metadata when it spans multiple segments. A CUDA virtual address, DMA-BUF file descriptor, or userspace mmap offset cannot serve as a DMA address.
- The byte offset of a slot within a region is `uint64_t(slot_id) * slot_stride`. DAQIRI rounds slot stride up to a multiple of 256 bytes. The descriptor length bounds the operation, including when stride includes padding. Check `slot_id < slot_count`, `length <= slot_stride`, and that the complete interval is inside the mapped region before issuing DMA. Check arithmetic for overflow and split transactions where the DMA mapping requires it.

## Start and stop a session

```mermaid
sequenceDiagram
    participant H as DAQIRI
    participant D as Board driver
    participant F as FPGA
    H->>D: Exclusive open, GET_CAPS, GET_STATUS
    H->>D: REGISTER_REGION for each GPU queue
    H->>D: CONFIGURE_QUEUES with epoch and queue bindings
    D->>F: Provide queue context while DMA is disabled
    D-->>H: Return ring mmap layout and doorbell IDs
    H->>D: mmap coherent queue memory
    H->>H: Publish initial RX credits
    H->>D: RING_DOORBELL for each initialized RX queue
    H->>D: START with the configured epoch
    D->>F: Enable queue DMA and inspect preposted work
    Note over H,F: Exchange descriptors and payloads
    H->>D: STOP with timeout
    D->>F: Stop fetching work and quiesce all DMA
    F-->>D: All DMA stopped
    D-->>H: quiesced = 1
    H->>D: Unmap, UNREGISTER_REGION, close
```

For discovery, DAQIRI opens an explicit `/dev/…` address directly. For a PCI BDF such as `0000:65:00.0`, it reads `/sys/bus/pci/devices/0000:65:00.0/daqiri_pcie/char` and opens `/dev/char/<major>:<minor>`. If the attribute cannot supply a device number, the fallback is `/dev/daqiri-pcie-0000_65_00_0`. Enforce one open session per device.

Each ioctl request begins with the native Linux UAPI header below. The magic
is encoded as the bytes `44 51 50 43` (`DQPC`) on the supported little-endian host. The ioctl type is `0xD1`. The operation table gives command numbers within that type. Use the definitions in the [canonical C header][abi] for the complete ioctl encodings and payload structs.

![16-byte Linux ioctl header. Byte offsets 0x00 magic, 0x04 major, 0x06 minor, 0x08 struct size, 0x0c flags.](../images/pcie-ioctl-header.svg)

| Command | Input and result |
| --- | --- |
| `0x00 GET_CAPS` | Report ABI header, capability bits, and limits for regions, queues, ring depth, and minimum slot alignment. DAQIRI checks magic and major version. The driver must support the actual v1.1 layouts used by the client. |
| `0x01 REGISTER_REGION` | Import the file descriptor for the given direction, byte size, slot stride, and slot count. Return a region ID unique within the device session. |
| `0x02 UNREGISTER_REGION` | Release the region identified by ID after DMA can no longer reference it. |
| `0x03 CONFIGURE_QUEUES` | Bind the epoch and each queue to its region and requested depth. Return `mmap_offset`, `mmap_bytes`, and per-queue doorbell ID and ring mappings. Both ring depths must match the request. |
| `0x04 START` | Enable DMA for the configured epoch. RX work may already be visible and its doorbell may already have been written before this call. Check the producer counter when enabling the queue. |
| `0x05 STOP` | Stop accepting work. Set `quiesced` only after all payload, descriptor, and counter DMA has stopped. A timeout does not authorize releasing memory. |
| `0x06 RESET` | Synchronously stop DMA, invalidate stale queue context, and use `new_epoch` for the reset. Return failure when synchronous quiescence cannot be guaranteed. |
| `0x07 GET_STATUS` | Report status flags, a fatal code, reset count, and RX/TX completion counts. DAQIRI rejects an already-running or fatal device on open and monitors these flags and reset count while active. |
| `0x08 RING_DOORBELL` | Signal the queue identified by direction, queue ID, and driver-assigned doorbell ID. Forward the 32-bit value to the endpoint. |

Capability bits `0 DMABUF_PCIE` and `2 DMA_FENCE` are required by the hardware provider. `1 NV_P2P` is reserved, `3 DEVICE_RESET` advertises reset support, and `4 MULTI_QUEUE` is required when either direction has more than one queue. The minimum slot alignment returned by the driver must be a positive divisor of 256. Status bits are `0 RUNNING`, `1 QUIESCED`, and `2 FATAL`.

## Shared-memory layouts

The two ring mappings for a queue are ordered work at index `0` and completion at index `1`. Each mapping gives a control offset, entry-array offset, and depth. The offsets are relative to byte zero of the userspace mapping returned by `mmap` at `mmap_offset`. The driver must supply the corresponding DMA addresses to the endpoint through its board-specific setup interface.

### Ring control block

Each ring uses a 192-byte control block aligned to 64 bytes. Initialize both counters to zero and set `mask = depth - 1` before exposing the mapping. Each counter has exactly one writer. Reserved bytes should be zero on initialization.

![192-byte ring control. Byte offsets 0x000 producer, 0x040 consumer, 0x080 depth, 0x084 mask. Each row ends in 56 reserved bytes.](../images/pcie-ring-control.svg)

### Work and completion entry

Both rings use the same 32-byte entry, with no gaps between entries. All fields are little-endian. The queue context supplies direction, so an entry carries no direction field.

![32-byte ring entry. Byte offsets 0x00 epoch, 0x08 sequence, 0x10 region ID, 0x14 slot ID, 0x18 length, 0x1c status, 0x1e flags.](../images/pcie-ring-entry.svg)

| Field | Work ring | Completion ring |
| --- | --- | --- |
| `epoch` | Session value supplied to `CONFIGURE_QUEUES` and `START`. | Echo the work entry. Reject work for any other epoch before touching its slot. |
| `sequence` | DAQIRI's per-queue submission token. Reusing a slot gives it a new token. | Echo the work entry. The token is independent of ring index and payload contents. |
| `region_id`, `slot_id` | The queue's region ID and zero-based slot index. | Echo both fields from the work entry. |
| `length` | RX capacity in bytes or exact TX read length. | Actual RX byte count, at most the advertised capacity. Echo exact TX length on success. |
| `status` | Zero. | One of the completion status values below. |
| `flags` | Zero. | Emit zero for v1.1. |

Completion status values are `0 OK`, `1 BAD_DESCRIPTOR`, `2 LENGTH_ERROR`, `3 DMA_FAULT`, `4 DEVICE_RESET`, and `5 INTERNAL_ERROR`. A nonzero status or malformed completion makes DAQIRI mark the interface unhealthy and stop accepting TX submissions. If an error cannot be safely reported in a completion, stop the affected DMA path and report `FATAL` through the driver.

### Example RX entry bytes

For epoch `0x0102030405060708`, sequence 42, region 3, and slot 7, this
credit offers 4096 bytes. The successful completion reports 1500 bytes. The
two entries differ only in the four length bytes at offset `0x18`.

```text
           0x00 epoch              0x08 sequence           0x10 region 0x14 slot   0x18 length 0x1c  0x1e
RX credit  08 07 06 05 04 03 02 01 2a 00 00 00 00 00 00 00 03 00 00 00 07 00 00 00 00 10 00 00 00 00 00 00
RX done    08 07 06 05 04 03 02 01 2a 00 00 00 00 00 00 00 03 00 00 00 07 00 00 00 dc 05 00 00 00 00 00 00
```

## Ring progress and DMA ordering

| Ring | Producer | Consumer |
| --- | --- | --- |
| Work, RX or TX | DAQIRI | Endpoint |
| Completion, RX or TX | Endpoint | DAQIRI |

1. Read the peer's counter with acquire semantics before using newly published entries or newly freed ring space. Each side owns and updates its own 64-bit counter. Ensure counter accesses are coherent and untorn across the host and endpoint.
2. Compute occupancy as unsigned 64-bit `producer - consumer`. Zero means empty, `depth` means full, and a difference greater than `depth` signals corruption. Use `counter & mask` only to index the array. The counters themselves keep advancing across ring wraps. For example, depth 8 with producer 11 and consumer 7 has four occupied entries at indices 7, 0, 1, and 2.
3. Finish writing entries before publishing the producer counter with release semantics. Finish reading entries into local storage before publishing the consumer counter with release semantics. A hardware producer uses the ordering and fencing mechanisms of its DMA engine and PCIe requester to enforce these relationships.
4. A full completion ring applies backpressure. Keep completions until entries can be published, or reserve completion space before accepting more work. Freeing a work-ring entry only frees descriptor storage. The slot remains owned by that operation until its completion.
5. DAQIRI increments the queue's doorbell value after publishing work and again after consuming completions. The doorbell signals that either host-owned counter may have advanced. Re-read both as needed; the value itself is independent of either ring index and wraps at 32 bits. A queue stalled on completion capacity must resume when space is available. DAQIRI polls the completion producer. If notification fails after publication, DAQIRI stops further submissions and retains device-owned slots until completion or DMA quiescence.

### RX and TX slot ownership

```mermaid
sequenceDiagram
    participant H as DAQIRI and application
    participant F as FPGA
    participant G as GPU payload memory
    rect rgba(50, 120, 210, 0.1)
    Note over H,G: RX from FPGA to GPU
    H->>F: Post credit with slot, capacity and sequence
    F->>G: Write payload within the advertised capacity
    F->>F: Fence payload writes
    F-->>H: Publish RX completion with actual length
    H->>H: Apply CUDA visibility operation if needed
    H->>G: Application reads payload and finishes CUDA work
    H->>F: Free returns credit with a new sequence
    end
    rect rgba(60, 150, 90, 0.1)
    Note over H,G: TX from GPU to FPGA
    H->>G: Application writes payload and finishes CUDA work
    H->>F: Submit slot, exact length and sequence
    F->>G: Issue payload reads
    G-->>F: All payload read data returned
    F-->>H: Publish TX completion with original length
    H->>H: Reclaim slot for later TX
    end
```

For RX, enforce **payload DMA writes visible → completion entry visible → completion producer visible**. Use a DMA fence that covers the payload path to GPU memory. Prevent PCIe Relaxed Ordering or traffic routed through independent DMA channels from letting the completion pass the writes it acknowledges. DAQIRI's CUDA visibility operation is a separate step after the host reads a valid RX completion. For TX, wait for every payload read to return before publishing completion. For both directions, advance the completion producer only after the completion entry is visible in host memory.

## Quiescence and bring-up

An epoch change invalidates old descriptors and completions, but cannot cancel DMA already on the fabric. Stop new descriptor fetches, retire or safely cancel outstanding work, and fence writes and drain reads before returning quiescence. DAQIRI attempts reset when stop cannot confirm quiescence. If both fail, DAQIRI retains the provider and DMA-backed allocations to avoid freeing memory the device might still access.

1. Run the [software loopback and fault cases][benchmark] to establish the application ownership and payload-validation baseline.
2. Bring up one RX queue and one TX queue independently on the endpoint. Inspect both counters on each ring and compare echoed fields against the work entries.
3. Use small rings to exercise wrap and completion backpressure. Hold an RX burst while the device writes other slots and confirm its data stays intact. Verify a delayed TX read prevents the slot from being reclaimed.
4. Test reset and stop with outstanding DMA, and verify a new epoch never consumes stale work. Exercise malformed lengths, unknown slots, and duplicate completions in a test setup.
5. Add queues with overlapping numeric RX and TX IDs and distinct regions. Confirm doorbells, ring counters, and DMA addresses stay scoped to the intended queue.

For a hardware test with an emulated endpoint, see
[BlueField-3 PCIe emulation](../benchmarks/pcie_benchmarking.md#test-with-bluefield-3-pcie-emulation).

[abi]: https://github.com/NVIDIA/daqiri/blob/main/include/daqiri/pcie_abi.h
[benchmark]: ../benchmarks/pcie_benchmarking.md
