// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES.
// SPDX-License-Identifier: Apache-2.0
// Platform probe: real concurrent control calls and resume-to-poller CPU activity.
#include <arpa/inet.h>
#include <pthread.h>
#include <time.h>

#include <atomic>
#include <chrono>
#include <exception>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "src/engines/ibverbs/daqiri_ibverbs_engine.h"

namespace daqiri {
class IbverbsEngineRxTestPeer {
 public:
  static bool flows_match(IbverbsEngine& engine, const std::vector<FlowId>& ids) {
    std::lock_guard<std::mutex> guard(engine.flow_lock_);
    if (engine.dynamic_flows_.size() != ids.size()) return false;
    for (auto id : ids) {
      const auto it = engine.dynamic_flows_.find(id);
      if (it == engine.dynamic_flows_.end() || it->second.rule == nullptr ||
          it->second.state != IbverbsEngine::DynamicFlowState::ACTIVE)
        return false;
    }
    return true;
  }
  static bool paused(IbverbsEngine& engine) {
    return engine.rx_paused_.load();
  }

  static std::vector<clockid_t> clocks(IbverbsEngine& engine) {
    std::vector<clockid_t> result;
    for (auto& queue : engine.rx_queues_) {
      if (queue->worker.joinable()) {
        clockid_t clock;
        if (pthread_getcpuclockid(queue->worker.native_handle(), &clock) != 0)
          throw std::runtime_error("poller CPU clock unavailable");
        result.push_back(clock);
      }
    }
    return result;
  }
};
}  // namespace daqiri

namespace {
using namespace daqiri;
using Clock = std::chrono::steady_clock;
void require(bool value, const char* message) {
  if (!value) throw std::runtime_error(message);
}
void success(Status status) {
  require(status == Status::SUCCESS, "unexpected status");
}
uint64_t nanos(clockid_t clock) {
  timespec value{};
  require(clock_gettime(clock, &value) == 0, "clock_gettime failed");
  return uint64_t(value.tv_sec) * 1000000000ULL + value.tv_nsec;
}
FlowRuleConfig rule(int queue) {
  FlowRuleConfig flow{};
  flow.name_ = "race_" + std::to_string(queue);
  flow.action_.type_ = FlowType::QUEUE;
  flow.action_.id_ = queue;
  flow.match_.type_ = FlowMatchType::IPV4_UDP;
  flow.match_.udp_dst_ = 49101 + queue;
  return flow;
}
FlowOpResult completion(FlowOpId op) {
  FlowOpResult result{};
  const auto end = Clock::now() + std::chrono::seconds(5);
  while (Clock::now() < end) {
    const auto status = poll_flow_op(&result);
    if (status == Status::SUCCESS) {
      require(result.op_id_ == op, "unexpected flow completion");
      success(result.status_);
      return result;
    }
    require(status == Status::NOT_READY, "poll_flow_op failed");
    std::this_thread::yield();
  }
  throw std::runtime_error("flow operation timeout");
}
void race(IbverbsEngine& engine, int cycles) {
  std::atomic<bool> start{false}, stop{false};
  uint64_t pauses[2]{};
  uint64_t resumes = 0;
  std::mutex error_mutex;
  std::exception_ptr error;
  auto guard = [&](auto body) {
    while (!start.load(std::memory_order_acquire)) std::this_thread::yield();
    try {
      body();
    } catch (...) {
      std::lock_guard<std::mutex> lock(error_mutex);
      if (!error) error = std::current_exception();
      stop.store(true);
    }
  };
  auto controls = [&](uint64_t& calls, Status (*control)()) {
    while (!stop.load() || calls < cycles) {
      success(control());
      ++calls;
      std::this_thread::yield();
    }
  };
  std::thread p1([&] { guard([&] { controls(pauses[0], pause_rx); }); });
  std::thread p2([&] { guard([&] { controls(pauses[1], pause_rx); }); });
  std::thread r([&] { guard([&] { controls(resumes, resume_rx); }); });

  auto attach = [&](bool batch) {
    FlowOpId op = 0;
    success(batch ? add_rx_flows_async(0, {rule(0), rule(1)}, &op)
                  : add_rx_flow_async(0, rule(0), &op));
    require(op != 0, "add returned zero operation ID");
    auto result = completion(op);
    require(result.type_ == (batch ? FlowOpType::ADD_RX_BATCH : FlowOpType::ADD_RX) &&
                result.flow_ids_.size() == (batch ? 2 : 1) &&
                IbverbsEngineRxTestPeer::flows_match(engine, result.flow_ids_),
            "successful additions did not install the expected steering");
    return result.flow_ids_;
  };
  auto detach = [&](const std::vector<FlowId>& ids) {
    for (auto id : ids) {
      FlowOpId op = 0;
      success(delete_flow_async(id, &op));
      require(op != 0, "delete returned zero operation ID");
      auto result = completion(op);
      require(result.type_ == FlowOpType::DELETE && result.flow_id_ == id,
              "wrong deletion completion");
    }
    require(IbverbsEngineRxTestPeer::flows_match(engine, {}), "deleted flow remained installed");
  };

  int adds = 0;
  start.store(true, std::memory_order_release);
  try {
    // Bound real NIC rule programming separately from rapid control calls.
    for (; adds < 128 && !stop.load(); ++adds) {
      auto ids = attach(adds % 2 != 0);
      success(pause_rx());
      require(IbverbsEngineRxTestPeer::flows_match(engine, ids), "pause changed installed flows");
      detach(ids);
    }
  } catch (...) {
    std::lock_guard<std::mutex> lock(error_mutex);
    if (!error) error = std::current_exception();
  }
  stop.store(true);
  p1.join();
  p2.join();
  r.join();
  if (error) std::rethrow_exception(error);
  require(adds == 128, "hardware steering stress did not complete");
  require(
      pauses[0] >= uint64_t(cycles) && pauses[1] >= uint64_t(cycles) && resumes >= uint64_t(cycles),
      "concurrent control stress did not complete");
  success(resume_rx());
  auto ids = attach(false);
  success(pause_rx());
  require(
      IbverbsEngineRxTestPeer::paused(engine) && IbverbsEngineRxTestPeer::flows_match(engine, ids),
      "installed flow did not survive a pause");
  detach(ids);
  ids = attach(true);
  require(IbverbsEngineRxTestPeer::paused(engine), "flow programming cleared the RX pause");
  std::cout << "RX_PAUSE_RACE {\"cycles\":" << cycles << ",\"added\":" << adds << ",\"pauses\":["
            << pauses[0] << ',' << pauses[1] << "],\"resumes\":" << resumes
            << ",\"paused_flows_at_shutdown\":" << ids.size() << "}\n";
}
void pending_packets() {
  auto flow = rule(0);
  flow.match_.udp_dst_ = 49001;
  FlowOpId op = 0;
  success(add_rx_flow_async(0, flow, &op));
  const auto id = completion(op).flow_id_;
  char mac[6]{};
  success(get_mac_addr(0, mac));
  char destination[18]{};
  std::snprintf(destination, sizeof(destination), "%02x:%02x:%02x:%02x:%02x:%02x",
                static_cast<unsigned char>(mac[0]), static_cast<unsigned char>(mac[1]),
                static_cast<unsigned char>(mac[2]), static_cast<unsigned char>(mac[3]),
                static_cast<unsigned char>(mac[4]), static_cast<unsigned char>(mac[5]));
  const auto log_level = get_log_level();
  // One metadata object leaves later received packets waiting after the first
  // burst. Suppress the expected metadata-exhaustion diagnostics in this probe.
  set_log_level(LogSeverity::CRITICAL);
  std::cout << "RX_PAUSE_READY {\"series\":99,\"count\":16,\"queues\":1,\"first\":0,"
            << "\"destination\":\"" << destination << "\"}" << std::endl;
  std::string sent;
  const bool acknowledged = bool(std::getline(std::cin, sent));
  if (!sent.empty() && sent.back() == '\r') sent.pop_back();
  require(acknowledged && sent == "sent", "missing finite-send acknowledgment");
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  success(delete_flow_async(id, &op));
  completion(op);
  success(pause_rx());
  std::this_thread::sleep_for(std::chrono::milliseconds(5));
  auto receive = [](uint32_t first) {
    BurstParams* burst = nullptr;
    const auto end = Clock::now() + std::chrono::seconds(5);
    while (get_rx_burst(&burst, 0, 0) == Status::NOT_READY && Clock::now() < end)
      std::this_thread::yield();
    require(burst != nullptr, "pending received packets were not delivered");
    try {
      require(get_num_packets(burst) == 8, "unexpected pending burst length");
      for (uint32_t i = 0; i < 8; ++i) {
        uint32_t sequence = 0;
        std::memcpy(&sequence, static_cast<char*>(get_packet_ptr(burst, i)) + 54, 4);
        require(ntohl(sequence) == first + i, "pending packet sequence mismatch");
      }
    } catch (...) {
      free_all_packets_and_burst_rx(burst);
      throw;
    }
    free_all_packets_and_burst_rx(burst);
  };
  receive(0);  // Already published bursts remain readable while RX workers are paused.
  BurstParams* empty = nullptr;
  require(get_rx_burst(&empty, 0, 0) == Status::NOT_READY,
          "paused worker collected pending packets");
  success(resume_rx());  // No attached flow or new traffic: collect packets received earlier.
  receive(8);
  success(pause_rx());
  set_log_level(log_level);
  std::cout
      << "RX_PAUSE_PENDING_PACKETS {\"published_while_paused\":8,\"collected_after_resume\":8}\n";
}

void resume(IbverbsEngine& engine, int samples) {
  const auto clocks = IbverbsEngineRxTestPeer::clocks(engine);
  require(!clocks.empty(), "resume measurement needs dedicated RX pollers");
  std::vector<uint64_t> resume_calls;
  std::vector<uint64_t> active_activity;
  std::cout << "RX_PAUSE_RESUME {\"unit\":\"ns\",\"pollers\":" << clocks.size()
            << ",\"resume_to_cpu_activity\":[";
  for (int sample = 0; sample < samples; ++sample) {
    success(pause_rx());
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    std::vector<uint64_t> before;
    for (auto clock : clocks) before.push_back(nanos(clock));
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    for (size_t i = 0; i < clocks.size(); ++i)
      require(nanos(clocks[i]) == before[i], "poller was still consuming CPU while paused");
    const auto begin = Clock::now();
    success(resume_rx());
    resume_calls.push_back(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - begin).count());
    bool all_active = false;
    while (!all_active) {
      all_active = true;
      for (size_t i = 0; i < clocks.size(); ++i)
        all_active = all_active && nanos(clocks[i]) > before[i];
      require(Clock::now() - begin < std::chrono::seconds(1), "resume failed to resume pollers");
    }
    if (sample) std::cout << ',';
    std::cout << std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - begin).count();
  }
  std::cout << "],\"active_resume_call\":[";
  for (int sample = 0; sample < samples; ++sample) {
    std::vector<uint64_t> before;
    for (auto clock : clocks) before.push_back(nanos(clock));
    const auto begin = Clock::now();
    success(resume_rx());
    if (sample) std::cout << ',';
    std::cout << std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - begin).count();
    bool all_active = false;
    while (!all_active) {
      all_active = true;
      for (size_t i = 0; i < clocks.size(); ++i)
        all_active = all_active && nanos(clocks[i]) > before[i];
      require(Clock::now() - begin < std::chrono::seconds(1), "active poller made no progress");
    }
    active_activity.push_back(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - begin).count());
  }
  std::cout << "],\"paused_resume_call\":[";
  for (size_t i = 0; i < resume_calls.size(); ++i) {
    if (i) std::cout << ',';
    std::cout << resume_calls[i];
  }
  std::cout << "],\"active_to_cpu_activity\":[";
  for (size_t i = 0; i < active_activity.size(); ++i) {
    if (i) std::cout << ',';
    std::cout << active_activity[i];
  }
  std::cout << "]}\n";
  success(pause_rx());
}
}  // namespace
int main(int argc, char** argv) {
  bool initialized = false;
  try {
    require(argc >= 3,
            "usage: daqiri_rx_pause_control config.yaml race|resume|pending-packets [count]");
    NetworkConfig config;
    success(parse_network_config(argv[1], config));
    if (std::string(argv[2]) == "pending-packets") {
      config.rx_meta_buffers_ = 2;
      config.ifs_[0].rx_.queues_.resize(1);
      config.ifs_[0].rx_.queues_[0].timeout_us_ = 0;
      config.ifs_[0].rx_.queues_[0].common_.batch_size_ = 8;
    }
    success(daqiri_init(config));
    initialized = true;
    auto& engine = dynamic_cast<IbverbsEngine&>(EngineFactory::get_active_engine());
    const int count = argc > 3 ? std::stoi(argv[3]) : 2000;
    if (std::string(argv[2]) == "race")
      race(engine, count);
    else if (std::string(argv[2]) == "resume")
      resume(engine, count);
    else if (std::string(argv[2]) == "pending-packets")
      pending_packets();
    else
      throw std::runtime_error("unknown mode");
    daqiri::shutdown();
    return 0;
  } catch (const std::exception& error) {
    if (initialized) daqiri::shutdown();
    std::cerr << "FAIL: " << error.what() << '\n';
    return 1;
  }
}
