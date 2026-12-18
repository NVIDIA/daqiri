// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <daqiri/daqiri.h>
#include <cuda_runtime_api.h>
#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using daqiri::Status;

struct Flow {
  int port = 0;
  int queue = 0;
  int core = 0;
  std::atomic<uint64_t> bytes{0};
  std::atomic<bool> ready{false};
  std::atomic<bool> finished{false};
  Clock::time_point start{};
  Clock::time_point end{};
  uint64_t chunks = 0;
};

void receive(Flow& flow, uint64_t expected, bool require_device, std::atomic<bool>& stop,
             std::mutex& error_mutex, std::string& error_message) {
  try {
    if (flow.core < 0 || flow.core >= CPU_SETSIZE) {
      throw std::runtime_error("invalid application CPU");
    }
    cpu_set_t affinity;
    CPU_ZERO(&affinity);
    CPU_SET(flow.core, &affinity);
    if (pthread_setaffinity_np(pthread_self(), sizeof(affinity), &affinity) != 0) {
      throw std::runtime_error("could not pin application CPU");
    }
    flow.ready.store(true);
    uint64_t delivered = 0;
    while (!stop.load() && delivered < expected) {
      daqiri::BurstParams* raw = nullptr;
      const auto status = daqiri::get_rx_burst(&raw, flow.port, flow.queue);
      if (status == Status::NULL_PTR) {
        std::this_thread::yield();
        continue;
      }
      if (status != Status::SUCCESS || raw == nullptr) {
        throw std::runtime_error("DAQIRI get_rx_burst returned " +
                                 std::to_string(static_cast<int>(status)));
      }
      const std::unique_ptr<daqiri::BurstParams, decltype(&daqiri::free_all_packets_and_burst_rx)>
          burst(raw, &daqiri::free_all_packets_and_burst_rx);
      if (delivered == 0) {
        flow.start = Clock::now();
        if (require_device) {
          cudaPointerAttributes attributes{};
          if (cudaPointerGetAttributes(&attributes, daqiri::get_packet_ptr(raw, 0)) !=
                  cudaSuccess ||
              attributes.type != cudaMemoryTypeDevice) {
            throw std::runtime_error("DAQIRI did not return a device pointer");
          }
        }
      }
      const auto size = daqiri::get_burst_tot_byte(raw);
      if (size == 0 || size > expected - delivered) {
        throw std::runtime_error("unexpected burst byte count");
      }
      delivered += size;
      flow.chunks += daqiri::get_num_packets(raw);
      flow.bytes.store(delivered, std::memory_order_relaxed);
    }
    flow.end = Clock::now();
  } catch (const std::exception& error) {
    std::lock_guard<std::mutex> lock(error_mutex);
    if (error_message.empty()) {
      error_message = "port=" + std::to_string(flow.port) + " queue=" + std::to_string(flow.queue) +
                      ": " + error.what();
    }
    stop.store(true);
  }
  flow.finished.store(true);
}

double seconds(Clock::duration duration) {
  return std::chrono::duration<double>(duration).count();
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 5) {
    std::cerr << "Usage: " << argv[0] << " CONFIG LANES BYTES_PER_FLOW {device|host}\n";
    return 2;
  }
  try {
    const auto target = std::stoull(argv[3]);
    const bool require_device = std::string(argv[4]) == "device";
    std::ifstream input(argv[2]);
    std::vector<std::unique_ptr<Flow>> flows;
    int port, queue, cpu;
    while (input >> port >> queue >> cpu) {
      auto flow = std::make_unique<Flow>();
      flow->port = port;
      flow->queue = queue;
      flow->core = cpu;
      flows.push_back(std::move(flow));
    }
    if (flows.empty() || target == 0) {
      throw std::runtime_error("need at least one flow and a positive byte count");
    }
    if (daqiri::daqiri_init_from_yaml_file(argv[1]) != Status::SUCCESS) {
      throw std::runtime_error("DAQIRI initialization failed");
    }
    std::atomic<bool> stop{false};
    std::mutex error_mutex;
    std::string error;
    std::vector<std::thread> workers;
    for (const auto& flow : flows) {
      workers.emplace_back(receive, std::ref(*flow), target, require_device, std::ref(stop),
                           std::ref(error_mutex), std::ref(error));
    }
    while (!stop.load() && !std::all_of(flows.begin(), flows.end(),
                                        [](const auto& flow) { return flow->ready.load(); })) {
      std::this_thread::yield();
    }
    const auto timer = Clock::now();
    auto sample_time = timer;
    if (!stop.load()) {
      std::cout << "READY" << std::endl;
    }
    std::cout << std::fixed << std::setprecision(6);
    while (!stop.load() && !std::all_of(flows.begin(), flows.end(),
                                        [](const auto& flow) { return flow->finished.load(); })) {
      sample_time += std::chrono::seconds(1);
      std::this_thread::sleep_until(sample_time);
      std::cout << "SAMPLE " << seconds(Clock::now() - timer);
      for (const auto& flow : flows) {
        std::cout << ' ' << flow->bytes.load(std::memory_order_relaxed);
      }
      std::cout << std::endl;
      if (Clock::now() - timer > std::chrono::seconds(200)) {
        stop.store(true);
      }
    }
    for (auto& worker : workers) {
      worker.join();
    }
    daqiri::shutdown();
    if (stop.load()) {
      throw std::runtime_error(error.empty() ? "receive timed out" : error);
    }
    auto first = Clock::time_point::max();
    auto last = Clock::time_point::min();
    uint64_t total = 0;
    for (const auto& flow : flows) {
      if (flow->bytes.load() != target) {
        throw std::runtime_error("receiver did not get the configured byte count");
      }
      total += flow->bytes.load();
      first = std::min(first, flow->start);
      last = std::max(last, flow->end);
      const double duration = seconds(flow->end - flow->start);
      std::cout << "FLOW " << flow->port << ' ' << flow->queue << ' ' << flow->core << ' '
                << flow->bytes.load() << ' ' << flow->chunks << ' ' << duration << ' '
                << flow->bytes.load() * 8e-9 / duration << '\n';
    }
    std::cout << "TOTAL " << total << ' ' << seconds(last - first) << ' '
              << total * 8e-9 / seconds(last - first) << '\n';
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
