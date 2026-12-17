/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <daqiri/daqiri.h>
#include <yaml-cpp/yaml.h>

#include <arpa/inet.h>
#include <netinet/ether.h>
#include <sched.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using daqiri::Status;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr int kDataBytes = 8192;
constexpr int kFillerBytes = 2000;
constexpr int kBurstSize = 128;
constexpr uint64_t kPacketsPerSecondUpperBound = 1'250'000;

void check(Status status, const char* operation) {
  if (status != Status::SUCCESS) {
    throw std::runtime_error(std::string(operation) + " failed (" +
                             std::to_string(static_cast<int>(status)) + ")");
  }
}

void check_cuda(cudaError_t status, const char* operation) {
  if (status != cudaSuccess) {
    throw std::runtime_error(std::string(operation) + ": " + cudaGetErrorString(status));
  }
}

struct Session {
  ~Session() {
    daqiri::shutdown();
  }
};

void free_device(void* ptr) {
  cudaFree(ptr);
}

void pin(int cpu) {
  if (cpu < 0 || cpu >= CPU_SETSIZE) throw std::runtime_error("invalid application CPU");
  cpu_set_t mask;
  CPU_ZERO(&mask);
  CPU_SET(cpu, &mask);
  if (sched_setaffinity(0, sizeof(mask), &mask)) {
    throw std::runtime_error("could not pin the application CPU");
  }
}

struct Ports {
  uint16_t data;
  uint16_t filler;
};

daqiri::UDPIPV4Pkt make_header(const YAML::Node& settings, uint16_t port, int size) {
  daqiri::UDPIPV4Pkt frame{};
  ether_addr source{}, destination{};
  if (!ether_aton_r(settings["source_mac"].as<std::string>().c_str(), &source) ||
      !ether_aton_r(settings["destination_mac"].as<std::string>().c_str(), &destination)) {
    throw std::runtime_error("invalid source or destination MAC address");
  }
  std::memcpy(frame.eth.h_source, source.ether_addr_octet, ETH_ALEN);
  std::memcpy(frame.eth.h_dest, destination.ether_addr_octet, ETH_ALEN);
  frame.eth.h_proto = htons(ETH_P_IP);
  frame.ip.version = 4;
  frame.ip.ihl = 5;
  frame.ip.ttl = 64;
  frame.ip.protocol = IPPROTO_UDP;
  frame.ip.tot_len = htons(size - sizeof(ethhdr));
  in_addr source_ip{}, destination_ip{};
  if (inet_pton(AF_INET, settings["source_ip"].as<std::string>().c_str(), &source_ip) != 1 ||
      inet_pton(AF_INET, settings["destination_ip"].as<std::string>().c_str(), &destination_ip) !=
          1) {
    throw std::runtime_error("invalid source or destination IPv4 address");
  }
  frame.ip.saddr = source_ip.s_addr;
  frame.ip.daddr = destination_ip.s_addr;
  frame.udp.source = htons(port);
  frame.udp.dest = htons(port);
  frame.udp.len = htons(size - sizeof(ethhdr) - sizeof(iphdr));
  // Raw ibverbs SEND requests IPv4 and UDP checksum offload.
  return frame;
}

void transmit(daqiri::NetworkConfig& config, const YAML::Node& settings, Ports ports,
              std::chrono::seconds duration) {
  const auto& interface = config.ifs_.front();
  if (!interface.rx_.queues_.empty() || interface.tx_.queues_.size() != 1) {
    throw std::runtime_error("TX requires a single TX queue and no RX queues");
  }
  const auto& queue = interface.tx_.queues_.front();
  if (queue.poll_mode_ != daqiri::QueuePollMode::INDIRECT || queue.pacing_mbps_ ||
      queue.buffer_mode_ != daqiri::TxBufferMode::CYCLIC || queue.common_.mrs_.size() != 1 ||
      queue.common_.batch_size_ != kBurstSize || interface.tx_.accurate_send_) {
    throw std::runtime_error("TX requires one unpaced indirect cyclic queue with batch size 128");
  }
  const auto& name = queue.common_.mrs_.front();
  const auto& region = config.mrs_.at(name);
  daqiri::MemoryRegionRequirements requirements;
  check(daqiri::get_memory_region_requirements(config, requirements), "get TX memory requirements");
  const auto& memory = requirements.at(name);
  if (memory.kind != daqiri::MemoryKind::DEVICE || region.buf_size_ < kDataBytes ||
      memory.num_bufs < kBurstSize || memory.num_bufs % 2) {
    throw std::runtime_error("TX requires an even number of GPU slots sized for 8192-byte frames");
  }

  const auto data = make_header(settings, ports.data, kDataBytes);
  const auto filler = make_header(settings, ports.filler, kFillerBytes);
  std::vector<uint8_t> prepared(memory.capacity);
  for (size_t slot = 0; slot < memory.num_bufs; ++slot) {
    const auto& header = slot % 2 == 0 ? data : filler;
    std::memcpy(prepared.data() + slot * memory.slot_size, &header, sizeof(header));
  }
  check_cuda(cudaSetDevice(region.affinity_), "select TX GPU");
  void* ptr = nullptr;
  check_cuda(cudaMalloc(&ptr, memory.capacity), "allocate TX GPU slots");
  std::unique_ptr<void, decltype(&free_device)> gpu_slots(ptr, free_device);
  check_cuda(cudaMemcpy(ptr, prepared.data(), prepared.size(), cudaMemcpyHostToDevice),
             "upload alternating frames");
  check(daqiri::daqiri_init(config, {{name, {ptr, memory.capacity}}}), "initialize TX DAQIRI");
  Session session;
  const int port = daqiri::get_port_id(interface.name_);
  if (port < 0) throw std::runtime_error("could not resolve TX port");
  pin(settings["app_cpu"].as<int>());

  uint64_t bursts = 0;
  const auto end = Clock::now() + duration;
  while (Clock::now() < end) {
    auto* burst = daqiri::create_tx_burst_params();
    if (!burst) continue;
    daqiri::set_header(burst, port, queue.common_.id_, kBurstSize, 1);
    if (!daqiri::is_tx_burst_available(burst)) {
      daqiri::free_tx_metadata(burst);
      continue;
    }
    const auto allocation = daqiri::get_tx_packet_burst(burst);
    if (allocation != Status::SUCCESS) {
      daqiri::free_tx_metadata(burst);
      if (allocation == Status::NO_FREE_PACKET_BUFFERS) continue;
      check(allocation, "acquire TX buffers");
    }

    // An even burst preserves the data/filler phase across cyclic slot wrap.
    for (int i = 0; i < kBurstSize; ++i) {
      burst->pkt_lens[0][i] = i % 2 == 0 ? kDataBytes : kFillerBytes;
    }
    const auto sent = daqiri::send_tx_burst(burst);
    if (sent == Status::NO_SPACE_AVAILABLE) continue;  // Consumed by raw ibverbs.
    if (sent != Status::SUCCESS) {
      daqiri::free_all_packets_and_burst_tx(burst);
      check(sent, "send TX burst");
    }
    ++bursts;
  }
  check(daqiri::wait_for_tx_idle(2000), "drain TX");
  daqiri::print_stats();
  std::cout << "data_sent=" << bursts * kBurstSize / 2 << " filler_sent=" << bursts * kBurstSize / 2
            << '\n';
  if (!bursts) throw std::runtime_error("no frames submitted");
}

void receive(daqiri::NetworkConfig& config, const YAML::Node& settings, Ports ports,
             const char* csv_path, std::chrono::seconds duration) {
  const auto& interface = config.ifs_.front();
  const auto& rx = interface.rx_;
  if (rx.queues_.size() != 1 || !interface.tx_.queues_.empty() || !rx.hardware_timestamps_ ||
      !rx.flow_isolation_ || rx.queues_.front().poll_mode_ != daqiri::QueuePollMode::DIRECT ||
      rx.queues_.front().cqe_compression_) {
    throw std::runtime_error("RX requires an isolated direct queue with hardware timestamps");
  }
  const auto data_rule = std::find_if(rx.flows_.begin(), rx.flows_.end(), [&](const auto& flow) {
    return flow.match_.udp_dst_ == ports.data && flow.action_.type_ == daqiri::FlowType::QUEUE &&
           flow.action_.id_ == rx.queues_.front().common_.id_;
  });
  const bool filler_drop = std::any_of(rx.flows_.begin(), rx.flows_.end(), [&](const auto& flow) {
    return flow.match_.udp_dst_ == ports.filler && flow.action_.type_ == daqiri::FlowType::DROP;
  });
  if (data_rule == rx.flows_.end() || !filler_drop) {
    throw std::runtime_error("RX requires a data UDP queue rule and a filler UDP drop rule");
  }

  std::ofstream output(csv_path);
  if (!output) throw std::runtime_error("could not open output CSV");
  const size_t capacity = (duration.count() + 1) * kPacketsPerSecondUpperBound;
  std::vector<uint64_t> timestamps(capacity);  // Touch pages before starting RX.
  size_t received = 0;
  check(daqiri::daqiri_init(config), "initialize RX DAQIRI");
  Session session;
  const int port = daqiri::get_port_id(interface.name_);
  if (port < 0) throw std::runtime_error("could not resolve RX port");
  pin(settings["app_cpu"].as<int>());
  std::cout << "RX ready" << std::endl;

  const auto start_deadline = Clock::now() + 30s;
  auto idle_deadline = start_deadline;
  while (Clock::now() < idle_deadline) {
    daqiri::BurstParams* raw = nullptr;
    const auto status = daqiri::get_rx_burst(&raw, port, rx.queues_.front().common_.id_);
    if (status == Status::NOT_READY) continue;
    check(status, "poll RX");
    std::unique_ptr<daqiri::BurstParams, decltype(&daqiri::free_all_packets_and_burst_rx)> burst(
        raw, daqiri::free_all_packets_and_burst_rx);
    const auto count = daqiri::get_num_packets(raw);
    if (count > capacity - received) {
      throw std::runtime_error("RX capture exceeded its budget; check the configured duration");
    }
    for (size_t i = 0; i < count; ++i) {
      if (daqiri::get_packet_flow_id(raw, i) != data_rule->id_ ||
          daqiri::get_packet_length(raw, i) != kDataBytes) {
        throw std::runtime_error("unexpected frame on the data queue");
      }
      auto& timestamp = timestamps[received];
      check(daqiri::get_packet_rx_timestamp(raw, i, &timestamp), "read hardware RX timestamp");
      if (!timestamp || (received && timestamp <= timestamps[received - 1])) {
        throw std::runtime_error("invalid or non-increasing hardware RX timestamp");
      }
      ++received;
    }
    idle_deadline = Clock::now() + 250ms;
  }

  if (received < 2) throw std::runtime_error("fewer than two data frames received");
  output << "packet_index,rx_timestamp_ns\n";
  for (size_t i = 0; i < received; ++i) {
    output << i << ',' << timestamps[i] << '\n';
  }
  output.close();
  if (!output) throw std::runtime_error("could not write output CSV");
  daqiri::print_stats();
  std::cout << "data_received=" << received << " csv=" << csv_path << '\n';
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const std::string role = argc > 1 ? argv[1] : "";
    if (role == "tx" ? argc < 3 || argc > 4 : role != "rx" || argc < 4 || argc > 5) {
      std::cerr << "Usage: daqiri_example_filler_pacing tx CONFIG [SECONDS]\n"
                << "       daqiri_example_filler_pacing rx CONFIG RX.csv [TX_SECONDS]\n";
      return 2;
    }
    const int duration_arg = role == "tx" ? 3 : 4;
    int seconds = 12;
    if (argc > duration_arg) {
      const std::string value = argv[duration_arg];
      const char* end = value.data() + value.size();
      const auto parsed = std::from_chars(value.data(), end, seconds);
      if (parsed.ec != std::errc{} || parsed.ptr != end || seconds < 1 || seconds > 60) {
        throw std::runtime_error("duration must be an integer from 1 to 60 seconds");
      }
    }
    const auto settings = YAML::LoadFile(argv[2])["filler_pacing"];
    const Ports ports{settings["data_udp_port"].as<uint16_t>(),
                      settings["filler_udp_port"].as<uint16_t>()};
    if (!ports.data || !ports.filler || ports.data == ports.filler) {
      throw std::runtime_error("data and filler must have distinct nonzero UDP ports");
    }
    daqiri::NetworkConfig config{};
    check(daqiri::parse_network_config_from_yaml_file(argv[2], config), "parse DAQIRI config");
    if (config.common_.stream_type != daqiri::StreamType::RAW ||
        config.common_.engine != daqiri::EngineType::IBVERBS ||
        config.common_.loopback_ != daqiri::LoopbackType::DISABLED || config.ifs_.size() != 1) {
      throw std::runtime_error("configure a single cabled raw ibverbs port per role");
    }
    if (role == "tx") {
      transmit(config, settings, ports, std::chrono::seconds(seconds));
    } else {
      receive(config, settings, ports, argv[3], std::chrono::seconds(seconds));
    }
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "filler pacing: " << error.what() << '\n';
    return 1;
  }
}
