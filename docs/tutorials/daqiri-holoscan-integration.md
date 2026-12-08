---
hide:
  - navigation
---

# DAQIRI + Holoscan SDK (HSDK) Integration

This C++ example requires **Holoscan SDK 5.0.0 or newer**. DAQIRI receives raw
Ethernet frames on a ConnectX NIC, reorders UDP payloads by sequence number,
and converts packed int4 samples to FP32 on the GPU. A Holoscan source publishes
each finished batch as a device tensor. The sink prints its dimensions.

## Prerequisites

For a native build, use Ubuntu 24.04, CUDA 13, a CUDA 13-compatible NVIDIA
driver (R580 or newer), CMake 4.0 or newer, and the Holoscan Core development
package (5.0.0 or newer). NVIDIA also provides the
`nvcr.io/nvidia/clara-holoscan/holoscan:v5.0.0-cuda13` development image.
Build both libraries in the same environment. For the receive test, use a
GPUDirect-capable GPU, a ConnectX port, and a connected peer. See the
[SDK installation guide](https://docs.nvidia.com/holoscan/sdk-user-guide/5-0/setup/sdk-installation)
and the [DAQIRI system configuration tutorial](system_configuration.md).

Install DAQIRI with its raw ibverbs engine. See the
[bare-metal build guide](bare-metal-cmake-build.md) for dependencies. Run these
commands from the DAQIRI checkout.

```bash
export DAQIRI_PREFIX="$PWD/install-holoscan"
cmake -S . -B build-holoscan -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_SHARED_LIBS=ON -DDAQIRI_ENGINE=ibverbs -DDAQIRI_BUILD_PYTHON=OFF
cmake --build build-holoscan -j
cmake --install build-holoscan --prefix "$DAQIRI_PREFIX"
```

## Configure DAQIRI

Save this as `rx.yaml`. Set the PCI address to the receive port and choose CPU
cores available to the receiver. The example uses CUDA device 0 for both
memory regions. Run with one visible GPU so DAQIRI and Holoscan use the same
device. The offsets below count from the beginning of the untagged Ethernet
frame and match the smoke-test sender.

```yaml
daqiri:
  cfg:
    version: 1
    stream_type: raw
    engine: ibverbs
    master_core: 3
    log_level: "info"
    memory_regions:
      - name: rx_gpu             # raw RX packet buffers the NIC DMAs into
        kind: device
        affinity: 0
        num_bufs: 16384
        buf_size: 2048
      - name: reorder_gpu        # holds one reordered + quantized output batch each
        kind: device
        affinity: 0
        num_bufs: 128
        buf_size: 4063232        # >= packets_per_batch * per-packet output bytes
    interfaces:
      - name: rx_port
        address: "<0000:00:00.0>"   # put the correct PCIe address of the NIC here
        rx:
          flow_isolation: true
          queues:
            - name: rx_q0
              id: 0
              cpu_core: 9
              batch_size: 256
              timeout_us: 20000
              memory_regions:
                - rx_gpu
          flows:
            - name: flow_0          # steer matching UDP packets to queue 0
              id: 201
              action:
                type: queue
                id: 0
              match:
                udp_src: 5000
                udp_dst: 5000
          # GPU reorder + quantize plan. DAQIRI reorders packets by their in-payload
          # sequence/batch number into a contiguous, gap-filled buffer and converts
          # the payload from int4 to fp32 on the GPU, writing one batch into
          # reorder_gpu. The operator just consumes the finished batch.
          reorder_configs:
            - name: rx_reorder_quantize
              reorder_engine: sw
              reorder_type: gpu
              memory_region: reorder_gpu
              payload_byte_offset: 64     # header bytes before the payload
              flow_ids:
                - 201
              data_types:
                input_type: int4          # on-the-wire payload format
                output_type: fp32         # quantized output dtype
                endianness: host
              method:
                seq_batch_number:
                  sequence_number:        # bits locating the per-packet sequence no.
                    bit_offset: 336
                    bit_width: 10
                  batch_number:           # bits locating the batch no.
                    bit_offset: 352
                    bit_width: 2
```

Each batch has 256 sequence slots. For the largest configured packet slot,
the reorder result takes up to `256 × (2048 − 64) × 2 × 4 = 4,063,232` bytes.
Each packed byte contains two int4 samples and each FP32 result occupies four
bytes. The same upper bound sizes the Holoscan tensor output. See the
[configuration reference](../api-reference/configuration.md) for the reorder
schema.

## Compose, compile, and run

Compose a `holoscan::Graph` by creating operators, binding typed parameters
with `set_params()`, and connecting typed ports. Each operator declares its
ports in `setup()` and its timing in `contract()`. The source polls on a clock
tick. The sink selects the sample that triggered it and skips the activation
if that sample is missing.

`holoscan::compile()` checks those declarations and produces an `ExecutionPlan`
with queue and pool bounds, execution partitions, and CUDA stream assignments.
Bind the output pool to device 0 in the compile options to match DAQIRI.
Operators in a partition execute serially. The sample uses a bounded
`RunSession` so it stops even when the receive queue stays empty. See the
[Holoscan 4.x migration guide](https://docs.nvidia.com/holoscan/sdk-user-guide/5-0/introduction/migrating-from-4x)
for the mapping from the earlier runtime.

### Tensor ownership and CUDA ordering

DAQIRI owns the packet and reorder buffers. Holoscan owns the preallocated
tensor pool declared by the source. The source waits on DAQIRI's completion
event before reading batch metadata, which includes a GPU-produced batch ID.
It copies into a tensor loan on the Holoscan compute stream and waits for the
copy before returning the burst to DAQIRI. After the source commits and emits
the loan, Holoscan orders the sink's access and tracks tensor lifetime for its
pool. This adapter incurs one device-to-device copy with two explicit host
waits per batch. See
[Holoscan tensor pools and stream ordering](https://docs.nvidia.com/holoscan/sdk-user-guide/5-0/data-and-payloads/tensors-in-depth).

Save this as `main.cpp`.

```cpp
#include <daqiri/daqiri.h>
#include <holoscan/holoscan.hpp>

#include <cuda_runtime_api.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

using namespace std::chrono_literals;

constexpr std::uint64_t kMaxBatchBytes = 4063232;
constexpr DLDataType kFp32{kDLFloat, 32, 1};
constexpr holoscan::TensorRepresentation kDeviceBatch{
    .memory_kind = holoscan::MemoryKind::kCudaDevice, .dtype = kFp32, .rank = 2U};

struct RxParams {
  std::string interface_name = "rx_port";
};

HOLOSCAN_PARAM_SCHEMA(
    RxParams, holoscan::param_schema("daqiri.tutorial.RxParams", 1),
    holoscan::field<&RxParams::interface_name>("interface_name"));

class DaqiriRxOp final : public holoscan::Operator<RxParams> {
 public:
  holoscan::Output<holoscan::Tensor> output;

  void setup(holoscan::OperatorSpec& spec) override {
    spec.output(output, "out")
        .max_emits_per_compute(1U)
        .produces_tensor(holoscan::TensorOutputSpec{
            .representation = kDeviceBatch,
            .bounds = holoscan::tensor_bounds(kMaxBatchBytes),
            .storage = holoscan::TensorOutputStorage::kRuntimePool,
        });
  }

  holoscan::Contract contract() const override {
    holoscan::Contract result;
    result.trigger(holoscan::OnClock{.period = 1ms});
    return result;
  }

  void start() override {
    port_id_ = daqiri::get_port_id(params().interface_name);
    if (port_id_ < 0) {
      throw std::runtime_error("DAQIRI interface was not found");
    }
  }

  holoscan::expected<void, holoscan::Error> compute(
      holoscan::ExecutionContext& context) override {
    daqiri::BurstParams* received = nullptr;
    const auto status = daqiri::get_rx_burst(&received, port_id_, 0);
    if (status == daqiri::Status::NOT_READY) {
      return {};
    }
    if (status != daqiri::Status::SUCCESS || received == nullptr) {
      return holoscan::make_unexpected(
          holoscan::Error{holoscan::ErrorCode::kFailure, "DAQIRI RX failed"});
    }
    const auto release = [](daqiri::BurstParams* burst) {
      daqiri::free_all_packets_and_burst_rx(burst);
    };
    std::unique_ptr<daqiri::BurstParams, decltype(release)> burst(received, release);
    if ((burst->hdr.hdr.burst_flags & daqiri::DAQIRI_BURST_FLAG_REORDERED) == 0U) {
      return {};
    }

    if (burst->event == nullptr || cudaEventSynchronize(burst->event) != cudaSuccess) {
      return holoscan::make_unexpected(
          holoscan::Error{holoscan::ErrorCode::kFailure, "DAQIRI reorder did not complete"});
    }

    daqiri::ReorderBurstInfo info{};
    if (daqiri::get_reorder_burst_info(burst.get(), &info) != daqiri::Status::SUCCESS ||
        info.payload_len % sizeof(float) != 0 || info.aggregate_len == 0 ||
        info.aggregate_len > kMaxBatchBytes ||
        info.aggregate_len != std::uint64_t{info.packets_per_batch} * info.payload_len) {
      return holoscan::make_unexpected(
          holoscan::Error{holoscan::ErrorCode::kFailure, "Invalid DAQIRI GPU batch"});
    }

    const std::array<std::int64_t, 2> shape{
        info.packets_per_batch, static_cast<std::int64_t>(info.payload_len / sizeof(float))};
    auto loan = output.allocate_tensor(holoscan::TensorLoanRequest{.shape = shape, .dtype = kFp32});
    if (!loan) {
      return holoscan::make_unexpected(std::move(loan).error());
    }

    const auto stream = context.cuda_stream();
    auto writer = loan->write(stream);
    if (!writer) {
      return holoscan::make_unexpected(std::move(writer).error());
    }
    if (cudaMemcpyAsync(writer->data_as<float>(), daqiri::get_packet_ptr(burst.get(), 0),
                        info.aggregate_len, cudaMemcpyDeviceToDevice, stream.get()) != cudaSuccess ||
        cudaStreamSynchronize(stream.get()) != cudaSuccess) {
      return holoscan::make_unexpected(
          holoscan::Error{holoscan::ErrorCode::kFailure, "DAQIRI tensor copy failed"});
    }

    burst.reset();
    auto committed = std::move(*writer).commit();
    if (!committed) {
      return holoscan::make_unexpected(std::move(committed).error());
    }
    return output.emit(std::move(*loan),
                       holoscan::EmitOptions{.capture_time = context.activation_time()});
  }

 private:
  int port_id_ = -1;
};

class TensorSinkOp final : public holoscan::Operator<> {
 public:
  holoscan::Input<holoscan::Tensor> input;

  void setup(holoscan::OperatorSpec& spec) override {
    spec.input(input, "in").expects_tensor(
        holoscan::TensorInputSpec{.representation = kDeviceBatch});
  }

  holoscan::Contract contract() const override {
    holoscan::Contract result;
    result.trigger(holoscan::OnAnyInput{})
        .input(input, holoscan::Exact{})
        .on_missing(input, holoscan::Skip{});
    return result;
  }

  holoscan::expected<void, holoscan::Error> compute(holoscan::ExecutionContext&) override {
    auto sample = input.receive();
    if (!sample) {
      return holoscan::make_unexpected(std::move(sample).error());
    }
    const auto shape = sample->data.shape();
    std::cout << "Received FP32 tensor [" << shape[0] << ", " << shape[1] << "]" << std::endl;
    return {};
  }
};

int main(int argc, char** argv) try {
  if (argc != 2) {
    std::cerr << "Usage: daqiri_holoscan <rx.yaml|--plan-only>\n";
    return 1;
  }

  holoscan::Graph graph{"daqiri-rx"};
  auto rx = graph.op<DaqiriRxOp>("rx");
  rx.set_params(RxParams{.interface_name = "rx_port"});
  auto sink = graph.op<TensorSinkOp>("sink");
  (void)graph.add_flow(rx->output, sink->input, holoscan::ConnectionOptions{.queue_depth = 4U});
  graph.set_default_clock(graph.add_clock<holoscan::RealtimeClock>("clock"));

  holoscan::CompileOptions options;
  options.deployment.bind_tensor_output_device(holoscan::TensorOutputDevicePlacement{
      .operator_path = "rx",
      .output_port = "out",
      .device = holoscan::DeviceId{0},
  });
  const auto plan = holoscan::compile(graph, std::move(options));
  holoscan::log_diagnostics(plan);
  if (!plan.ok()) {
    return 1;
  }
  if (std::string_view{argv[1]} == "--plan-only") {
    std::cout << "DAQIRI RX plan admitted\n";
    return 0;
  }

  if (daqiri::daqiri_init(std::string{argv[1]}) != daqiri::Status::SUCCESS) {
    throw std::runtime_error("DAQIRI initialization failed");
  }
  struct DaqiriRun {
    ~DaqiriRun() { daqiri::shutdown(); }
  } daqiri_run;

  auto session = holoscan::run_async(plan);
  std::this_thread::sleep_for(15s);
  session.request_stop();
  session.wait();
  daqiri::print_stats();

  return session.termination() == holoscan::RunTermination::kStopped ? 0 : 1;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
```

`--plan-only` checks graph admission before acquiring the NIC or allocating
runtime buffers. In a live run, the session joins and releases its resources
before DAQIRI shuts down.

## Build and verify

In the same directory as `main.cpp` and `rx.yaml`, save this as
`CMakeLists.txt`.

```cmake
cmake_minimum_required(VERSION 4.0)
project(daqiri_holoscan LANGUAGES CXX)

find_package(holoscan 5.0.0 CONFIG REQUIRED)
find_package(daqiri CONFIG REQUIRED)

add_executable(daqiri_holoscan main.cpp)
target_link_libraries(daqiri_holoscan PRIVATE holoscan::core daqiri::daqiri CUDA::cudart)
```

```bash
cmake -S . -B build -DCMAKE_PREFIX_PATH="$DAQIRI_PREFIX"
cmake --build build -j
./build/daqiri_holoscan --plan-only
"$DAQIRI_PREFIX/bin/daqiri_config_validate" rx.yaml
```

The C++ build, graph admission, and YAML validation were verified with
Holoscan SDK 5.0.0 on arm64. Expect `DAQIRI RX plan admitted` and successful
YAML validation.

Start the receiver with the privileges required for raw ibverbs access and
memory registration.

```bash
sudo ./build/daqiri_holoscan rx.yaml
```

During the 15-second run, send frames from the connected peer. Save the
following as `send.py` on the peer with [Scapy](https://scapy.readthedocs.io/)
installed.

```python
import sys
import time

from scapy.all import Ether, IP, UDP, sendp

interface, rx_mac = sys.argv[1:]
for cycle in range(16):
    batch = cycle % 4
    frames = []
    for slot in reversed(range(256)):
        sequence = batch * 256 + slot
        # Ethernet + IPv4 + UDP occupies 42 bytes without VLAN tags or IP options.
        # The 22-byte application header places the int4 payload at frame byte 64.
        header = (sequence << 6).to_bytes(2, "big") + bytes([batch << 6]) + bytes(19)
        frames.append(
            Ether(dst=rx_mac) / IP(src="192.0.2.1", dst="192.0.2.2")
            / UDP(sport=5000, dport=5000) / (header + bytes([0x11]) * 256)
        )
    sendp(frames, iface=interface, verbose=False)
    time.sleep(0.1)
```

Run `sudo python3 send.py <tx-interface> <rx-mac>` on the peer. The sender
reverses the packet order within each batch to exercise sequence-based placement.
Verify that the receiver prints `Received FP32 tensor [256, 512]`, reports RX
activity in the DAQIRI counters, and exits successfully.
