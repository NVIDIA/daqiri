/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

// A simulated sensor streams sample packets to the application over DAQIRI. The application
// stages each packet on the GPU, where a kernel measures the signal peak and, when it leaves the
// target band, builds a control packet with a new gain. The application sends that packet back
// and the sensor applies the gain to the samples it sends next.

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <cuda_runtime.h>

#include <daqiri/daqiri.h>

#include "sensor_control_kernel.h"

namespace sensor_control {
namespace {

using daqiri::Status;

constexpr char kLoopback[] = "127.0.0.1";
constexpr int kPackets = 64;
constexpr std::chrono::milliseconds kTimeout{2000};

void check(Status status, const char* operation) {
  if (status != Status::SUCCESS) {
    throw std::runtime_error(std::string(operation) + " failed with status " +
                             std::to_string(static_cast<int>(status)));
  }
}

void check_cuda(cudaError_t err, const char* operation) {
  if (err != cudaSuccess) {
    throw std::runtime_error(std::string(operation) + ": " + cudaGetErrorString(err));
  }
}

// Socket transport: the UDP setup and the connection-ID form of the burst calls. Raw mode (see
// daqiri_bench_raw_tx_rx.yaml) has no bind or connect, receives by port and queue into GPU memory
// and needs the Ethernet/IPv4/UDP headers on TX, so it replaces this block and the host-to-GPU
// copy in run_control_loop. The kernel would then get a pointer past the 42 header bytes, which
// must be 4-byte aligned for the samples: pad the headers or use header-data split.
struct Connections {
  uintptr_t app;
  uintptr_t sensor;
};

Connections open_connections() {
  Connections conns{};
  uint16_t port = 0;
  check(daqiri::socket_bind_udp("", 0, &conns.app, &port), "socket_bind_udp");
  uint16_t sensor_port = 0;
  check(daqiri::socket_connect_udp(kLoopback, port, "", 0, &conns.sensor, &sensor_port),
        "socket_connect_udp");
  std::cout << "application on " << kLoopback << ':' << port << ", sensor on port " << sensor_port
            << '\n';
  return conns;
}

void close_connections(const Connections& conns) {
  check(daqiri::socket_close(conns.sensor), "socket_close (sensor)");
  check(daqiri::socket_close(conns.app), "socket_close (application)");
}

void send_packet(uintptr_t conn_id, const void* data, size_t size) {
  std::unique_ptr<daqiri::BurstParams, decltype(&daqiri::free_all_packets_and_burst_tx)> burst(
      daqiri::create_tx_burst_params(), daqiri::free_all_packets_and_burst_tx);
  daqiri::set_connection_id(burst.get(), conn_id);
  daqiri::set_num_packets(burst.get(), 1);
  check(daqiri::get_tx_packet_burst(burst.get()), "get_tx_packet_burst");
  std::memcpy(daqiri::get_packet_ptr(burst.get(), 0), data, size);
  check(daqiri::set_packet_lengths(burst.get(), 0, {static_cast<int>(size)}), "set_packet_lengths");
  // send_tx_burst takes ownership of the allocated socket TX burst.
  check(daqiri::send_tx_burst(burst.release()), "send_tx_burst");
}

bool receive_packet(uintptr_t conn_id, std::vector<uint8_t>& packet,
                    std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (true) {
    daqiri::BurstParams* burst = nullptr;
    const auto status = daqiri::get_rx_burst(&burst, conn_id, false);
    if (status == Status::NULL_PTR) {
      if (std::chrono::steady_clock::now() >= deadline) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::microseconds(100));
      continue;
    }
    check(status, "get_rx_burst");
    if (daqiri::get_num_packets(burst) != 1) {
      daqiri::free_all_packets_and_burst_rx(burst);
      throw std::runtime_error("Expected one packet per burst");
    }
    const auto* data = static_cast<const uint8_t*>(daqiri::get_packet_ptr(burst, 0));
    packet.assign(data, data + daqiri::get_packet_length(burst, 0));
    daqiri::free_all_packets_and_burst_rx(burst);
    return true;
  }
}

class Sensor {
 public:
  explicit Sensor(uintptr_t conn_id) : conn_id_(conn_id) {}

  // The source gets three times louder halfway through, so the loop has to correct twice.
  void send(uint32_t seq) {
    const float amplitude = seq < kPackets / 2 ? 8.0f : 24.0f;
    PacketHeader header{kMagic, kDataPacket, 0, seq, gain_};
    std::vector<uint8_t> packet(kDataBytes);
    std::memcpy(packet.data(), &header, sizeof(header));
    auto* samples = reinterpret_cast<float*>(packet.data() + sizeof(header));
    for (int i = 0; i < kSamples; i++) {
      samples[i] = gain_ * amplitude * std::sin(2.0f * float(M_PI) * i / kSamples + 0.1f * seq);
    }
    send_packet(conn_id_, packet.data(), packet.size());
  }

  // Waits up to timeout for a control packet and applies its gain.
  bool poll_control(std::chrono::milliseconds timeout) {
    std::vector<uint8_t> packet;
    if (!receive_packet(conn_id_, packet, timeout)) {
      return false;
    }
    PacketHeader header;
    if (packet.size() != sizeof(header)) {
      throw std::runtime_error("Sensor received a packet of unexpected size");
    }
    std::memcpy(&header, packet.data(), sizeof(header));
    if (header.magic != kMagic || header.type != kControlPacket) {
      throw std::runtime_error("Sensor received a packet that is not a control packet");
    }
    gain_ = header.gain;
    std::cout << "sensor: control for packet " << header.seq << ", gain set to " << gain_ << '\n';
    return true;
  }

  float gain() const {
    return gain_;
  }

 private:
  uintptr_t conn_id_;
  float gain_ = 1.0f;
};

bool run_control_loop() {
  const Connections conns = open_connections();
  const uintptr_t app = conns.app;
  Sensor sensor(conns.sensor);
  uint8_t* d_packet = nullptr;
  GpuDecision* d_decision = nullptr;
  check_cuda(cudaMalloc(&d_packet, kDataBytes), "cudaMalloc packet");
  check_cuda(cudaMalloc(&d_decision, sizeof(GpuDecision)), "cudaMalloc decision");

  int controls = 0;
  int missed_corrections = 0;
  bool awaiting_correction = false;
  std::vector<uint8_t> packet;
  for (uint32_t seq = 0; seq < kPackets; seq++) {
    sensor.send(seq);
    if (!receive_packet(app, packet, kTimeout)) {
      throw std::runtime_error("Application timed out waiting for packet " + std::to_string(seq));
    }
    if (packet.size() != kDataBytes) {
      throw std::runtime_error("Application received a packet of unexpected size");
    }

    // Socket payloads land in host memory, so stage them on the GPU before the kernel runs.
    check_cuda(cudaMemcpy(d_packet, packet.data(), kDataBytes, cudaMemcpyHostToDevice),
               "cudaMemcpy packet");
    check_cuda(launch_sensor_control_kernel(d_packet, d_decision), "sensor_control_kernel");
    GpuDecision decision;
    check_cuda(cudaMemcpy(&decision, d_decision, sizeof(decision), cudaMemcpyDeviceToHost),
               "cudaMemcpy decision");

    if (decision.send_control) {
      // A packet that arrives right after a correction must already be in band.
      if (awaiting_correction) {
        missed_corrections++;
      }
      send_packet(app, &decision.control, sizeof(decision.control));
      controls++;
      std::cout << "gpu: packet " << seq << " peak " << decision.peak << ", sending gain "
                << decision.control.gain << '\n';
      if (!sensor.poll_control(kTimeout)) {
        throw std::runtime_error("Sensor timed out waiting for the control packet");
      }
      awaiting_correction = true;
    } else {
      awaiting_correction = false;
    }
  }

  check_cuda(cudaFree(d_packet), "cudaFree packet");
  check_cuda(cudaFree(d_decision), "cudaFree decision");
  close_connections(conns);

  // Amplitude 8 needs one correction at the start and amplitude 24 one more halfway through.
  const float expected_gain = kTargetPeak / 24.0f;
  const bool gain_ok = std::fabs(sensor.gain() - expected_gain) < 0.01f * expected_gain;
  const bool ok = controls == 2 && missed_corrections == 0 && gain_ok;
  std::cout << "control packets: " << controls << ", final sensor gain: " << sensor.gain()
            << (ok ? ", PASS" : ", FAIL") << '\n';
  return ok;
}

}  // namespace

int run(int argc, char** argv) {
  if (argc != 2 || std::string(argv[1]) == "--help") {
    std::cout << "Usage: " << argv[0] << " <sensor control YAML>\n";
    return argc == 2 ? 0 : 1;
  }

  bool initialized = false;
  bool ok = false;
  try {
    int devices = 0;
    check_cuda(cudaGetDeviceCount(&devices), "cudaGetDeviceCount");
    daqiri::NetworkConfig config;
    check(daqiri::parse_network_config_from_yaml_file(argv[1], config), "parse_network_config");
    if (config.ifs_.size() != 1 || config.common_.protocol != daqiri::SocketProtocol::UDP) {
      throw std::runtime_error("Use the sensor control example YAML");
    }
    const auto& profile = config.ifs_.front().socket_;
    if (profile.mode_ != daqiri::SocketMode::DEFERRED || profile.local_ip_ != kLoopback ||
        !profile.remote_ip_.empty() || profile.remote_port_ != 0) {
      throw std::runtime_error("The example requires a deferred loopback profile without a peer");
    }
    // Socket TX and RX buffers take their size from the memory regions.
    for (const auto& [name, mr] : config.mrs_) {
      if (mr.buf_size_ < kDataBytes) {
        throw std::runtime_error("Memory region " + name + " needs buf_size of at least " +
                                 std::to_string(kDataBytes));
      }
    }
    check(daqiri::daqiri_init(config), "daqiri_init");
    initialized = true;
    ok = run_control_loop();
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
  }
  if (initialized) {
    daqiri::shutdown();
  }
  return ok ? 0 : 1;
}

}  // namespace sensor_control

int main(int argc, char** argv) {
  return sensor_control::run(argc, argv);
}
