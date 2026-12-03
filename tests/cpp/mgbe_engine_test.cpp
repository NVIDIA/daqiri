/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "src/engines/mgbe/daqiri_mgbe_engine.h"
#include "mgbe_pmd.hpp"
#include "mgbe_tap_daqiri.hpp"
#include "src/engines/mgbe/mgbe_flow.h"
#include <daqiri/daqiri.h>
#include <endian.h>
#include <arpa/inet.h>
#include <array>
#include <algorithm>
#include <cassert>
#include <cstring>
#include <functional>
#include <fstream>
#include <iterator>
#include <thread>
#include <chrono>
#include <atomic>
#include <sched.h>
#include <sys/socket.h>
#include <unistd.h>

namespace daqiri {
// Existing internal registration helpers used by EngineFactory. Keep the
// mock engine on the ordinary public API path without opening real hardware.
void initialize_engine(Engine* engine);
Engine* get_active_engine();
}  // namespace daqiri

namespace mgbe {
struct KernelTapTestAccess {
  static std::unique_ptr<KernelTap> adopt(const KernelTap::Options& options, int fd) {
    return std::unique_ptr<KernelTap>(new KernelTap(options, fd));
  }
};
}  // namespace mgbe

using namespace daqiri;
namespace {
constexpr uint32_t own = 1U << 31, first_last = (1U << 29) | (1U << 28);
struct Fixture {
  std::vector<mgbe::Descriptor> rx, tx;
  std::vector<uint8_t> rx_pool, tx_pool;
  std::vector<uint64_t> rx_chunks, tx_chunks;
  std::array<uint32_t, 1024> regs{};
  mgbe_pmd_status status{MGBE_PMD_RUNNING, 0, 1, 0};
  mgbe_pmd_info info{};
  int opened = 0, closed = 0;
  bool fail_start = false;
  Fixture(uint32_t ring = 64, uint32_t rx_buffers = 64, uint32_t tx_buffers = 64)
      : rx(ring), tx(ring), rx_pool(size_t(rx_buffers) * 2048), tx_pool(size_t(tx_buffers) * 2048) {
    info.abi = MGBE_PMD_ABI;
    info.ring_size = ring;
    info.rx_pool_size = rx_buffers;
    info.tx_pool_size = tx_buffers;
    info.mtu = 1500;
    info.slot_size = 2048;
    info.reg_size = 4096;
    info.rx_tail_offset = 0x12c;
    info.tx_tail_offset = 0x124;
    info.rx_completed_offset = 0x17c;
    info.rx_ring_dma = 0x10000;
    info.tx_ring_dma = 0x20000;
    info.rx_pool_dma = rx_buffers > 64 ? 0x10000000 : 0x30000;
    info.tx_pool_dma = tx_buffers > 64 ? 0x80000000 : 0x60000;
    for (size_t i = 0; i * MGBE_PMD_POOL_CHUNK_SIZE < rx_pool.size(); ++i)
      rx_chunks.push_back(info.rx_pool_dma + i * 2 * MGBE_PMD_POOL_CHUNK_SIZE);
    for (size_t i = 0; i * MGBE_PMD_POOL_CHUNK_SIZE < tx_pool.size(); ++i)
      tx_chunks.push_back(info.tx_pool_dma + i * 2 * MGBE_PMD_POOL_CHUNK_SIZE);
    info.mac[0] = 2;
    info.mac[5] = 7;
    for (size_t i = 0; i < rx.size(); ++i) {
      const auto addr = rx_chunks[i / 1024] + i % 1024 * 2048;
      rx[i].word[0] = htole32(addr);
      rx[i].word[1] = htole32(addr >> 32);
      rx[i].word[3] = htole32(own);
    }
  }
  mgbe::Queue::Mapping mapping() {
    return {rx.data(), tx.data(), rx_pool.data(), tx_pool.data(), regs.data(),
            &status,   info,      rx_chunks,      tx_chunks};
  }
  void receive(size_t slot) {
    const uint64_t addr = le32toh(rx[slot].word[0]) | uint64_t(le32toh(rx[slot].word[1])) << 32;
    size_t buffer = 0;
    while (buffer / 1024 < rx_chunks.size() &&
           !(addr >= rx_chunks[buffer / 1024] &&
             addr < rx_chunks[buffer / 1024] + MGBE_PMD_POOL_CHUNK_SIZE))
      buffer += 1024;
    assert(buffer / 1024 < rx_chunks.size());
    buffer += (addr - rx_chunks[buffer / 1024]) / 2048;
    std::memset(rx_pool.data() + buffer * 2048, int(slot + 1), 60);
    __atomic_store_n(&rx[slot].word[3], htole32(first_last | 60), __ATOMIC_RELEASE);
    __atomic_store_n(&regs[info.rx_completed_offset / 4], htole32(slot << 16), __ATOMIC_RELEASE);
  }
};
class FakePort : public MgbePort {
 public:
  explicit FakePort(Fixture& f) : f_(f), queue_(f.mapping()) {
    ++f_.opened;
  }
  ~FakePort() override {
    ++f_.closed;
  }
  mgbe::Queue& queue(uint32_t id = 0) override {
    if (id) throw std::out_of_range("mock queue");
    return queue_;
  }
  void start() override {
    if (f_.fail_start) throw std::runtime_error("simulated link fault");
  }

 private:
  Fixture& f_;
  mgbe::Queue queue_;
};
class TestEngine : public MgbeEngine {
 public:
  explicit TestEngine(Fixture& f) : f_(f) {}

 protected:
  std::unique_ptr<MgbePort> open_port(const std::string&, uint32_t ring, uint32_t mtu,
                                      uint32_t queues,
                                      const std::vector<mgbe_pmd_pool_sizes>& pools) override {
    assert(ring == f_.info.ring_size && mtu == 1500 && queues == 1);
    assert(pools.size() == 1 && pools[0].rx_buffers == f_.info.rx_pool_size &&
           pools[0].tx_buffers == f_.info.tx_pool_size);
    return std::make_unique<FakePort>(f_);
  }

 private:
  Fixture& f_;
};
NetworkConfig config() {
  NetworkConfig cfg{};
  assert(parse_network_config_from_yaml_file(MGBE_TEST_CONFIG, cfg) == Status::SUCCESS);
  for (auto& [name, mr] : cfg.mrs_) mr.num_bufs_ = 64;
  cfg.rx_meta_buffers_ = cfg.tx_meta_buffers_ = 2;
  assert(validate_network_config(cfg));
  return cfg;
}
BurstParams* tx_burst(TestEngine& engine) {
  auto* b = engine.create_tx_burst_params();
  assert(b);
  set_header(b, 0, 0, 1, 1);
  assert(engine.get_tx_packet_burst(b) == Status::SUCCESS);
  return b;
}
void validation() {
  assert(config_engine_from_string("mgbe", StreamType::RAW) == EngineType::MGBE);
  assert(engine_type_from_string("mgbe") == EngineType::MGBE);
  assert(engine_type_to_string(EngineType::MGBE) == "mgbe");
  assert(!engine_type_supports_stream_type(EngineType::MGBE, StreamType::SOCKET));
  const std::function<void(NetworkConfig&)> invalid[] = {
      [](auto& c) { c.common_.stream_type = StreamType::SOCKET; },
      [](auto& c) { c.common_.loopback_ = LoopbackType::LOOPBACK_TYPE_SW; },
      [](auto& c) { c.ifs_.push_back(c.ifs_[0]); },
      [](auto& c) { c.ifs_[0].address_ = "../../not-a-netdev"; },
      [](auto& c) { c.ifs_[0].rx_.hardware_timestamps_ = true; },
      [](auto& c) { c.ifs_[0].rx_.flows_.push_back(FlowConfig{}); },
      [](auto& c) {
        FlowConfig flow{};
        flow.match_.type_ = static_cast<FlowMatchType>(123);
        c.ifs_[0].rx_.flows_.push_back(flow);
      },
      [](auto& c) { c.ifs_[0].rx_.queues_[0].poll_mode_ = QueuePollMode::INDIRECT; },
      [](auto& c) { c.ifs_[0].tx_.queues_[0].common_.id_ = 1; },
      [](auto& c) { c.ifs_[0].tx_.queues_[0].common_.offloads_.push_back("tx_eth_src"); },
      [](auto& c) { c.ifs_[0].tx_.queues_[0].pacing_mbps_ = 1; },
      [](auto& c) { c.ifs_[0].tx_.accurate_send_ = true; },
      [](auto& c) { c.mrs_.at("RX").kind_ = MemoryKind::DEVICE; },
      [](auto& c) { c.mrs_.at("RX").owned_ = false; },
      [](auto& c) { c.mrs_.at("RX").num_bufs_ = 63; },
      [](auto& c) { c.mrs_.at("RX").buf_size_ = 9015; },
      [](auto& c) { c.rx_meta_buffers_ = 0; },
      [](auto& c) { c.ifs_[0].rx_.queues_.push_back(c.ifs_[0].rx_.queues_[0]); },
      [](auto& c) { c.ifs_[0].tx_.queues_[0].poll_mode_ = QueuePollMode::INVALID; },
  };
  for (const auto& change : invalid) {
    auto cfg = config();
    change(cfg);
    Fixture f;
    TestEngine engine(f);
    assert(!engine.set_config_and_initialize(cfg));
    assert(f.opened == 0);  // Validation happens before device/DMA acquisition.
  }
}
void external_memory_rejected_before_acquisition() {
  auto cfg = config();
  std::array<uint8_t, 64 * 2048> memory{};
  MemoryRegionBindings bindings{{"RX", {memory.data(), memory.size()}}};
  // Exercise public initialization as well as dispatch through Engine: a
  // rejected binding must keep its status, reset the factory, and open no NIC.
  assert(get_active_engine() == nullptr);
  assert(daqiri_init(cfg, bindings) == Status::NOT_SUPPORTED);
  assert(get_active_engine() == nullptr && get_engine_type() == EngineType::UNKNOWN);
  Fixture f;
  TestEngine engine(f);
  Engine& base = engine;
  assert(base.set_external_memory_regions(cfg, bindings) == Status::NOT_SUPPORTED);
  assert(f.opened == 0);
  assert(base.set_external_memory_regions(cfg, {}) == Status::SUCCESS);
  assert(engine.set_config_and_initialize(cfg) && f.opened == 1);
}
void independent_pool_capacities() {
  auto cfg = config();
  cfg.mrs_.at("RX").num_bufs_ = 65536;
  cfg.mrs_.at("TX").num_bufs_ = 51200;
  assert(validate_network_config(cfg) && validate_mgbe_config(cfg));
  Fixture f(4096, 65536, 51200);
  TestEngine engine(f);
  assert(engine.set_config_and_initialize(cfg));
  engine.shutdown();
  cfg.mrs_.at("RX").num_bufs_ = MGBE_PMD_MAX_POOL + 1;
  assert(!validate_mgbe_config(cfg));
}
void rx_ownership() {
  Fixture f;
  TestEngine engine(f);
  assert(engine.set_config_and_initialize(config()));
  BurstParams* first = nullptr;
  assert(engine.get_rx_burst(&first, 0, 0) == Status::NOT_READY && !first);
  f.receive(0);
  assert(engine.get_rx_burst(&first, 0, 0) == Status::SUCCESS);
  assert(engine.get_packet_length(first, 0) == 60);
  assert(engine.get_packet_ptr(first, 0) == f.rx_pool.data());
  assert(!engine.get_packet_ptr(first, -1) && !engine.get_packet_ptr(first, 1));
  f.receive(1);
  BurstParams* second = nullptr;
  assert(engine.get_rx_burst(&second, 0, 0) == Status::SUCCESS);
  BurstParams* extra = nullptr;
  assert(engine.get_rx_burst(&extra, 0, 0) == Status::NO_FREE_BURST_BUFFERS);
  engine.free_rx_burst(second);
  assert(!(le32toh(f.rx[1].word[3]) & own));  // Earlier held buffer blocks rearm.
  assert(static_cast<uint8_t*>(engine.get_packet_ptr(first, 0))[0] == 1);
  engine.free_all_packets(first);
  engine.free_rx_burst(first);
  engine.free_rx_burst(first);  // Duplicate release must not duplicate metadata.
  assert((le32toh(f.rx[0].word[3]) & own) && (le32toh(f.rx[1].word[3]) & own));
  f.receive(2);
  assert(engine.get_rx_burst(&first, 0, 0) == Status::SUCCESS);
  uint64_t timestamp = 1;
  assert(engine.get_packet_rx_timestamp(first, 0, &timestamp) == Status::NOT_SUPPORTED &&
         !timestamp);
  engine.free_rx_metadata(first);
  Status foreign = Status::SUCCESS;
  std::thread other([&] {
    BurstParams* b = nullptr;
    foreign = engine.get_rx_burst(&b, 0, 0);
  });
  other.join();
  assert(foreign == Status::INVALID_PARAMETER);
  f.status.state = MGBE_PMD_FAULT;
  assert(engine.get_rx_burst(&first, 0, 0) == Status::INTERNAL_ERROR && !first);
  engine.shutdown();
  assert(f.closed == 1 && !engine.is_initialized());
}
// Empty polls must not consume metadata, and held packets must survive polling.
void empty_poll_reuse() {
  Fixture f;
  TestEngine engine(f);
  assert(engine.set_config_and_initialize(config()));
  for (size_t turn = 0; turn < 256; ++turn) {
    BurstParams* b = nullptr;
    for (int poll = 0; poll < 100; ++poll)
      assert(engine.get_rx_burst(&b, 0, 0) == Status::NOT_READY && !b);
    f.receive(turn % 64);
    assert(engine.get_rx_burst(&b, 0, 0) == Status::SUCCESS);
    const auto* data = static_cast<uint8_t*>(engine.get_packet_ptr(b, 0));
    assert(data && data[0] == uint8_t(turn % 64 + 1));
    for (int poll = 0; poll < 10; ++poll) {
      BurstParams* empty = nullptr;
      assert(engine.get_rx_burst(&empty, 0, 0) == Status::NOT_READY && !empty);
      assert(engine.get_packet_length(b, 0) == 60 && data[0] == uint8_t(turn % 64 + 1));
    }
    engine.free_rx_burst(b);
    assert(le32toh(f.rx[turn % 64].word[3]) & own);
  }
}
void metadata_address_validation() {
  Fixture f, other_f;
  TestEngine engine(f), other(other_f);
  assert(engine.set_config_and_initialize(config()));
  assert(other.set_config_and_initialize(config()));
  BurstParams foreign{};
  assert(!engine.get_packet_ptr(&foreign, 0));
  assert(engine.get_packet_length(&foreign, 0) == 0);
  assert(engine.get_tx_packet_burst(&foreign) == Status::INVALID_PARAMETER);
  auto* b = tx_burst(engine);
  auto* alien = tx_burst(other);
  assert(!engine.get_packet_ptr(alien, 0));
  auto* interior = reinterpret_cast<BurstParams*>(reinterpret_cast<uint8_t*>(b) + 1);
  assert(!engine.get_packet_ptr(interior, 0));
  assert(engine.set_packet_lengths(interior, 0, {60}) == Status::INVALID_PARAMETER);
  engine.free_tx_burst(interior);
  assert(engine.get_packet_ptr(b, 0) == f.tx_pool.data());
  bool rejected = false;
  std::thread wrong_owner([&] { rejected = !engine.get_packet_ptr(b, 0); });
  wrong_owner.join();
  assert(rejected);
  engine.free_tx_burst(b);
  assert(!engine.get_packet_ptr(b, 0));
  engine.free_tx_burst(b);
  other.free_tx_burst(alien);
  engine.shutdown();
  assert(!engine.get_packet_ptr(b, 0));
  assert(engine.set_config_and_initialize(config()));
  auto* fresh = tx_burst(engine);
  assert(engine.get_packet_ptr(fresh, 0) == f.tx_pool.data());
  engine.free_tx_burst(fresh);
}
void idle_tx_reclamation_owner() {
  for (bool shared_owner : {false, true}) {
    Fixture f;
    TestEngine engine(f);
    assert(engine.set_config_and_initialize(config()));
    auto* tx = tx_burst(engine);
    assert(engine.set_packet_lengths(tx, 0, {60}) == Status::SUCCESS);
    assert(engine.send_tx_burst(tx) == Status::SUCCESS);
    f.tx[0].word[3] = htole32(first_last | 60);
    auto poll = [&] {
      BurstParams* rx = nullptr;
      assert(engine.get_rx_burst(&rx, 0, 0) == Status::NOT_READY && !rx);
    };
    if (shared_owner)
      poll();
    else {
      std::thread rx_owner(poll);
      rx_owner.join();
    }
    // Only the same RX/TX owner may service completions on an empty RX poll.
    assert((le32toh(f.tx[0].word[3]) == 0) == shared_owner);
    assert(engine.wait_for_tx_idle(0) == Status::SUCCESS);
  }
}
void tx_ownership_and_headers() {
  Fixture f;
  TestEngine engine(f);
  assert(engine.set_config_and_initialize(config()));
  auto* first = tx_burst(engine);
  auto* second = engine.create_tx_burst_params();
  assert(second && !engine.create_tx_burst_params());
  set_header(second, 0, 0, 1, 1);
  assert(engine.get_tx_packet_burst(second) == Status::RESOURCE_IN_USE);
  assert(engine.set_packet_lengths(first, 0, {1515}) == Status::INVALID_PARAMETER);
  assert(engine.set_packet_lengths(first, 0, {60}) == Status::SUCCESS);
  char mac[6] = {2, 0, 0, 0, 0, 8};
  assert(engine.set_eth_header(first, 0, mac) == Status::SUCCESS);
  assert(engine.set_ipv4_header(first, 0, 46, IPPROTO_UDP, htonl(0xc0000201), htonl(0xc0000202)) ==
         Status::SUCCESS);
  assert(engine.set_udp_header(first, 0, 26, 9000, 9001) == Status::SUCCESS);
  std::array<uint8_t, 18> payload{};
  payload.fill(0xa5);
  assert(engine.set_udp_payload(first, 0, payload.data(), payload.size()) == Status::SUCCESS);
  auto* frame = static_cast<uint8_t*>(engine.get_packet_ptr(first, 0));
  assert(frame == f.tx_pool.data() && frame[6] == 2 && frame[11] == 7);
  uint32_t sum = 0;
  for (int i = 14; i < 34; i += 2) sum += (uint16_t(frame[i]) << 8) | frame[i + 1];
  while (sum >> 16) sum = (sum & 0xffffU) + (sum >> 16);
  assert(sum == 0xffff && frame[42] == 0xa5);
  assert(engine.send_tx_burst(first) == Status::SUCCESS);
  assert(!engine.get_packet_ptr(first, 0));
  assert(le32toh(f.tx[0].word[3]) & own);
  assert(engine.wait_for_tx_idle(0) == Status::NOT_READY);
  assert(engine.get_tx_packet_burst(second) == Status::SUCCESS);
  assert(engine.get_packet_ptr(second, 0) == f.tx_pool.data() + 2048);
  engine.free_tx_metadata(second);  // Cancel without submitting its descriptor.
  f.tx[0].word[3] &= htole32(~own);
  assert(engine.wait_for_tx_idle(0) == Status::SUCCESS);
  // Exhaust the real mock TX ring: hardware-owned buffers cannot be reused.
  for (int i = 0; i < 63; ++i) {
    auto* b = tx_burst(engine);
    assert(engine.set_packet_lengths(b, 0, {60}) == Status::SUCCESS);
    assert(engine.send_tx_burst(b) == Status::SUCCESS);
  }
  auto* full = engine.create_tx_burst_params();
  set_header(full, 0, 0, 1, 1);
  assert(engine.get_tx_packet_burst(full) == Status::NO_FREE_PACKET_BUFFERS);
  engine.free_tx_burst(full);
}
template <typename F>
void until(F predicate) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (!predicate()) {
    assert(std::chrono::steady_clock::now() < end);
    std::this_thread::yield();
  }
}
uint32_t flags(const mgbe::Descriptor& d) {
  return le32toh(__atomic_load_n(&d.word[3], __ATOMIC_ACQUIRE));
}
void complete(mgbe::Descriptor& d) {
  __atomic_fetch_and(&d.word[3], htole32(~own), __ATOMIC_RELEASE);
}
std::vector<int> cpus() {
  cpu_set_t set;
  assert(sched_getaffinity(0, sizeof(set), &set) == 0);
  std::vector<int> result;
  for (int i = 0; i < CPU_SETSIZE; ++i)
    if (CPU_ISSET(i, &set)) result.push_back(i);
  assert(!result.empty());
  return result;
}
void tap_retries_tx_pressure() {
  Fixture f;
  TestEngine engine(f);
  assert(engine.set_config_and_initialize(config()));
  struct ActiveEngineGuard {
    Engine* previous = get_active_engine();
    explicit ActiveEngineGuard(Engine& current) {
      initialize_engine(&current);
    }
    ~ActiveEngineGuard() {
      initialize_engine(previous);
    }
  } active(engine);
  // Leave all usable TX descriptors hardware-owned. Metadata remains free,
  // so the public checked API reports NO_FREE_BURST_BUFFERS for this case.
  for (size_t i = 0; i < 63; ++i) {
    auto* burst = tx_burst(engine);
    assert(engine.set_packet_lengths(burst, 0, {60}) == Status::SUCCESS);
    assert(engine.send_tx_burst(burst) == Status::SUCCESS);
  }
  auto* probe = engine.create_tx_burst_params();
  assert(probe);
  set_header(probe, 0, 0, 1, 1);
  assert(get_tx_packet_burst(probe) == Status::NO_FREE_BURST_BUFFERS);
  free_all_packets_and_burst_tx(probe);
  int fds[2];
  assert(!socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, fds));
  mgbe::KernelTap::Options options;
  options.name = "mgbe-test";
  options.mac = {2, 0, 0, 0, 0, 1};
  options.worker_cpu = cpus().front();
  auto tap = mgbe::KernelTapTestAccess::adopt(options, fds[0]);
  std::array<uint8_t, 60> frame{};
  frame.fill(0xa5);
  assert(send(fds[1], frame.data(), frame.size(), 0) == ssize_t(frame.size()));
  until([&] { return tap->has_tx(); });
  for (size_t i = 0; i < 8; ++i) {
    assert(!mgbe::transmit_from_kernel(*tap));
    assert(tap->has_tx() && tap->stats().from_kernel_delivered == 0);
  }
  // Complete one descriptor and retry the same queued frame without a leak
  // or exception. The frame must be submitted once with its bytes intact.
  complete(f.tx[0]);
  assert(mgbe::transmit_from_kernel(*tap));
  assert(!tap->has_tx() && tap->stats().from_kernel_delivered == 1);
  assert(flags(f.tx[63]) & own);
  assert(!std::memcmp(f.tx_pool.data() + 63 * 2048, frame.data(), frame.size()));
  assert(!mgbe::transmit_from_kernel(*tap));
  close(fds[1]);
}
NetworkConfig indirect(bool rx = true, bool tx = true, bool separate = false) {
  auto cfg = config();
  const auto cores = cpus();
  auto& r = cfg.ifs_[0].rx_.queues_[0];
  auto& t = cfg.ifs_[0].tx_.queues_[0];
  if (rx) {
    r.poll_mode_ = QueuePollMode::INDIRECT;
    r.common_.cpu_core_ = std::to_string(cores.front());
    r.common_.batch_size_ = 4;
  }
  if (tx) {
    t.poll_mode_ = QueuePollMode::INDIRECT;
    t.common_.cpu_core_ = std::to_string(separate ? cores.back() : cores.front());
    t.common_.batch_size_ = 64;
  }
  assert(validate_network_config(cfg));
  return cfg;
}
BurstParams* batched_tx(TestEngine& engine, size_t n) {
  auto* b = engine.create_tx_burst_params();
  assert(b);
  set_header(b, 0, 0, n, 1);
  assert(engine.get_tx_packet_burst(b) == Status::SUCCESS);
  for (size_t i = 0; i < n; ++i) {
    assert(engine.set_packet_lengths(b, i, {60}) == Status::SUCCESS);
    std::memset(engine.get_packet_ptr(b, i), i + 1, 60);
  }
  assert(engine.get_burst_tot_byte(b) == n * 60);
  assert(engine.set_packet_lengths(b, 0, {100}) == Status::SUCCESS);
  assert(engine.set_packet_lengths(b, 0, {60}) == Status::SUCCESS);
  assert(b->hdr.hdr.nbytes == n * 60);
  return b;
}
BurstParams* next_rx(TestEngine& engine) {
  BurstParams* b = nullptr;
  until([&] { return engine.get_rx_burst(&b, 0, 0) == Status::SUCCESS; });
  return b;
}
void retained_rx_with_spare_pool(bool worker) {
  Fixture f(64, 129, 64);
  auto cfg = indirect(worker, false);
  cfg.mrs_.at("RX").num_bufs_ = 129;
  if (worker) cfg.ifs_[0].rx_.queues_[0].common_.batch_size_ = 1;
  TestEngine engine(f);
  assert(engine.set_config_and_initialize(cfg));
  f.receive(0);
  auto* held = next_rx(engine);
  auto* pointer = static_cast<uint8_t*>(engine.get_packet_ptr(held, 0));
  assert(pointer == f.rx_pool.data() && pointer[0] == 1);
  for (size_t i = 1; i < 64 * 8; ++i) {
    until([&] { return flags(f.rx[i % 64]) & own; });
    f.receive(i % 64);
    auto* current = next_rx(engine);
    assert(current->hdr.hdr.num_pkts == 1);
    assert(engine.get_packet_ptr(current, 0) != pointer);
    assert(static_cast<uint8_t*>(engine.get_packet_ptr(current, 0))[0] == uint8_t(i % 64 + 1));
    engine.free_rx_burst(current);
    assert(pointer[0] == 1);
  }
  engine.free_rx_burst(held);
  engine.shutdown();
}
void indirect_tx_pool_exhaustion() {
  Fixture f(64, 64, 129);
  auto cfg = indirect(false, true);
  cfg.mrs_.at("TX").num_bufs_ = 129;
  cfg.tx_meta_buffers_ = 4;
  TestEngine engine(f);
  assert(engine.set_config_and_initialize(cfg));
  auto* first = batched_tx(engine, 64);
  auto* held = batched_tx(engine, 64);
  auto* last = batched_tx(engine, 1);
  auto* extra = engine.create_tx_burst_params();
  assert(extra);
  set_header(extra, 0, 0, 1, 1);
  assert(engine.get_tx_packet_burst(extra) == Status::NO_FREE_PACKET_BUFFERS);
  engine.free_tx_burst(extra);
  assert(engine.send_tx_burst(first) == Status::SUCCESS);
  size_t completions = 0;
  until([&] {
    for (auto& d : f.tx)
      if (flags(d) & own) {
        complete(d);
        ++completions;
      }
    return completions == 64;
  });
  auto* reused = engine.create_tx_burst_params();
  assert(reused);
  set_header(reused, 0, 0, 64, 1);
  until([&] {
    const auto status = engine.get_tx_packet_burst(reused);
    assert(status == Status::SUCCESS || status == Status::NO_FREE_PACKET_BUFFERS);
    return status == Status::SUCCESS;
  });
  for (size_t i = 0; i < 64; ++i) {
    std::memset(engine.get_packet_ptr(reused, i), 0xff, 60);
    const auto* pointer = static_cast<const uint8_t*>(engine.get_packet_ptr(held, i));
    for (size_t byte = 0; byte < 60; ++byte) assert(pointer[byte] == uint8_t(i + 1));
  }
  assert(static_cast<const uint8_t*>(engine.get_packet_ptr(last, 0))[0] == 1);
  engine.free_tx_burst(held);
  engine.free_tx_burst(last);
  engine.free_tx_burst(reused);
  assert(engine.wait_for_tx_idle(1000) == Status::SUCCESS);
  engine.shutdown();
}
void indirect_rx(bool separate) {
  Fixture f;
  TestEngine engine(f);
  assert(engine.set_config_and_initialize(indirect(true, true, separate)));
  engine.run();  // Idempotent: initialization already started workers.
  for (size_t i = 0; i < 4; ++i) f.receive(i);
  auto* first = next_rx(engine);
  assert(first->hdr.hdr.num_pkts == 4);
  for (size_t i = 4; i < 8; ++i) f.receive(i);
  auto* second = next_rx(engine);
  engine.free_rx_burst(second);
  assert(!(flags(f.rx[4]) & own));  // Out-of-order return cannot release first.
  for (int i = 0; i < 4; ++i)
    assert(static_cast<uint8_t*>(engine.get_packet_ptr(first, i))[0] == i + 1);
  engine.free_rx_burst(first);
  until([&] { return flags(f.rx[7]) & own; });
  // Repeated metadata recycling and hardware-ring wraparound.
  for (size_t start = 8; start < 264; start += 4) {
    for (size_t i = start; i < start + 4; ++i) {
      until([&] { return flags(f.rx[i % 64]) & own; });
      f.receive(i % 64);
    }
    auto* b = next_rx(engine);
    assert(b->hdr.hdr.num_pkts == 4);
    for (int i = 0; i < 4; ++i) {
      assert(engine.get_packet_ptr(b, i) == f.rx_pool.data() + ((start + i) % 64) * 2048);
      engine.free_packet(b, i);
      engine.free_packet(b, i);  // Duplicate individual release is harmless.
    }
    engine.free_rx_metadata(b);
  }
  engine.shutdown();
  assert(f.closed == 1);
}
void indirect_rx_timeout_and_mixed() {
  Fixture f;
  TestEngine engine(f);
  auto cfg = indirect(true, false);
  cfg.ifs_[0].rx_.queues_[0].timeout_us_ = 1000;
  assert(engine.set_config_and_initialize(cfg));
  f.receive(0);
  auto* b = next_rx(engine);
  assert(b->hdr.hdr.num_pkts == 1);
  // A worker owns RX while the caller owns direct TX.
  auto* tx = tx_burst(engine);
  engine.free_tx_burst(tx);
  engine.free_rx_burst(b);
  until([&] { return flags(f.rx[0]) & own; });
  engine.shutdown();

  // timeout_us=0 holds an incomplete batch until enough packets arrive.
  assert(engine.set_config_and_initialize(indirect(true, false)));
  f.receive(0);
  const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(10);
  do {
    BurstParams* partial = nullptr;
    assert(engine.get_rx_burst(&partial, 0, 0) == Status::NOT_READY);
  } while (std::chrono::steady_clock::now() < end);
  engine.shutdown();  // Also releases a worker's partial RX batch safely.
}
void indirect_tx(bool rx_direct) {
  Fixture f;
  TestEngine engine(f);
  assert(engine.set_config_and_initialize(indirect(!rx_direct, true)));
  auto* b = batched_tx(engine, 64);
  assert(engine.wait_for_tx_idle(0) == Status::RESOURCE_IN_USE);
  assert(engine.send_tx_burst(b) == Status::SUCCESS);
  until([&] { return flags(f.tx[62]) & own; });
  assert(!(flags(f.tx[63]) & own));  // One unused descriptor, but 64 payload slots.
  assert(!engine.get_packet_ptr(b, 0));
  auto* extra = engine.create_tx_burst_params();
  assert(extra);
  set_header(extra, 0, 0, 1, 1);
  assert(!engine.is_tx_burst_available(extra));
  assert(engine.get_tx_packet_burst(extra) == Status::NO_FREE_PACKET_BUFFERS);
  complete(f.tx[1]);
  assert(engine.wait_for_tx_idle(0) == Status::NOT_READY);
  assert(engine.get_tx_packet_burst(extra) == Status::NO_FREE_PACKET_BUFFERS);
  complete(f.tx[0]);
  until([&] { return flags(f.tx[63]) & own; });
  for (size_t i = 2; i < 64; ++i) complete(f.tx[i]);
  assert(engine.wait_for_tx_idle(3000) == Status::SUCCESS);
  engine.free_tx_burst(extra);
  // Cancellation returns payload slots without posting, independently of SQ order.
  auto* cancelled = batched_tx(engine, 8);
  engine.free_packet(cancelled, 3);
  assert(engine.send_tx_burst(cancelled) == Status::INVALID_PARAMETER);
  engine.free_tx_burst(cancelled);
  for (size_t base = 64; base < 192; base += 8) {
    b = batched_tx(engine, 8);
    assert(engine.send_tx_burst(b) == Status::SUCCESS);
    until([&] { return flags(f.tx[(base + 7) % 64]) & own; });
    for (size_t i = base; i < base + 8; ++i) complete(f.tx[i % 64]);
    assert(engine.wait_for_tx_idle(3000) == Status::SUCCESS);
  }
  if (rx_direct) {
    f.receive(0);
    BurstParams* received = nullptr;
    assert(engine.get_rx_burst(&received, 0, 0) == Status::SUCCESS);
    engine.free_rx_burst(received);
  }
  engine.shutdown();
  assert(f.closed == 1);
}
void concurrent_indirect_tx() {
  Fixture f;
  TestEngine engine(f);
  auto cfg = indirect();
  cfg.tx_meta_buffers_ = 16;
  assert(engine.set_config_and_initialize(cfg));
  constexpr size_t senders = 4, bursts = 100, batch = 4;
  std::atomic<size_t> checked{0};
  // Model the NIC reading payloads before completing the descriptor, in SQ order.
  std::thread nic([&] {
    for (size_t seq = 0; seq < senders * bursts * batch; ++seq) {
      auto& d = f.tx[seq % 64];
      until([&] { return flags(d) & own; });
      const auto address = le32toh(d.word[0]) | (uint64_t(le32toh(d.word[1])) << 32);
      assert(address >= f.info.tx_pool_dma && address < f.info.tx_pool_dma + f.tx_pool.size());
      const auto* bytes = f.tx_pool.data() + (address - f.info.tx_pool_dma);
      const auto tag = bytes[0];
      assert(tag >= 1 && tag <= senders);
      for (size_t i = 1; i < 60; ++i) assert(bytes[i] == uint8_t(tag ^ i));
      checked.fetch_add(1, std::memory_order_relaxed);
      complete(d);
    }
  });
  std::vector<std::thread> producers;
  for (size_t sender = 1; sender <= senders; ++sender) {
    producers.emplace_back([&, sender] {
      for (size_t n = 0; n < bursts; ++n) {
        BurstParams* b = nullptr;
        until([&] {
          b = engine.create_tx_burst_params();
          return b != nullptr;
        });
        set_header(b, 0, 0, batch, 1);
        until([&] {
          const auto status = engine.get_tx_packet_burst(b);
          assert(status == Status::SUCCESS || status == Status::NO_FREE_PACKET_BUFFERS);
          return status == Status::SUCCESS;
        });
        for (size_t i = 0; i < batch; ++i) {
          assert(engine.set_packet_lengths(b, i, {60}) == Status::SUCCESS);
          auto* data = static_cast<uint8_t*>(engine.get_packet_ptr(b, i));
          data[0] = sender;
          for (size_t j = 1; j < 60; ++j) data[j] = sender ^ j;
        }
        assert(engine.send_tx_burst(b) == Status::SUCCESS);
      }
    });
  }
  for (auto& thread : producers) thread.join();
  nic.join();
  assert(engine.wait_for_tx_idle(3000) == Status::SUCCESS);
  assert(checked == senders * bursts * batch);
  engine.shutdown();
}
struct MultiFixture {
  std::array<std::array<std::unique_ptr<Fixture>, 4>, 4> ports;
  std::array<int, 4> opened{}, closed{};
  bool fail_second_start = false;
  bool fail_flows = false, fail_tap = false;
  std::array<mgbe_pmd_flow_program, 4> programs{};
  std::array<int, 4> tap_peer{{-1, -1, -1, -1}};
  ~MultiFixture() {
    for (int fd : tap_peer)
      if (fd >= 0) close(fd);
  }
  MultiFixture() {
    for (size_t p = 0; p < 4; ++p)
      for (size_t q = 0; q < 4; ++q) {
        ports[p][q] = std::make_unique<Fixture>();
        auto& info = ports[p][q]->info;
        info.channel = q;
        info.queue_count = 4;
        info.max_queues = 4;
        info.mac[5] = 7 + p;
        info.rx_tail_offset += q * 0x80;
        info.tx_tail_offset += q * 0x80;
        info.rx_completed_offset += q * 0x80;
      }
  }
};
class MultiPort final : public MgbePort {
 public:
  MultiPort(MultiFixture& f, size_t port, size_t count) : fixture_(f), port_(port) {
    ++f.opened[port];
    for (size_t q = 0; q < count; ++q)
      queues_.push_back(std::make_unique<mgbe::Queue>(f.ports[port][q]->mapping()));
  }
  ~MultiPort() override {
    ++fixture_.closed[port_];
  }
  mgbe::Queue& queue(uint32_t id = 0) override {
    return *queues_.at(id);
  }
  void start() override {
    if (port_ == 1 && fixture_.fail_second_start)
      throw std::runtime_error("second port link failed");
  }
  void configure_flows(const std::vector<mgbe::FlowRule>& rules, uint32_t fallback) override {
    if (fixture_.fail_flows) throw std::runtime_error("simulated parser failure");
    fixture_.programs[port_] = mgbe::compile_flows(rules, fallback, queues_.size());
  }

 private:
  MultiFixture& fixture_;
  size_t port_;
  std::vector<std::unique_ptr<mgbe::Queue>> queues_;
};
class MultiEngine final : public MgbeEngine {
 public:
  explicit MultiEngine(MultiFixture& f) : fixture_(f) {}

 protected:
  std::unique_ptr<MgbePort> open_port(const std::string& name, uint32_t ring, uint32_t mtu,
                                      uint32_t count,
                                      const std::vector<mgbe_pmd_pool_sizes>& pools) override {
    assert(ring == 64 && mtu == 1500 && count >= 1 && count <= 4);
    assert(pools.size() == count);
    for (const auto& pool : pools) assert(pool.rx_buffers == 64 && pool.tx_buffers == 64);
    return std::make_unique<MultiPort>(fixture_, name[4] - '0', count);
  }
  std::unique_ptr<mgbe::KernelTap> open_kernel_tap(
      const mgbe::KernelTap::Options& options) override {
    if (fixture_.fail_tap) throw std::runtime_error("simulated TAP failure");
    const size_t port = options.name[4] - '0';
    assert(options.name == "mgbe" + std::to_string(port) + "_0-tap");
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, pair) == 0);
    fixture_.tap_peer[port] = pair[1];
    return mgbe::KernelTapTestAccess::adopt(options, pair[0]);
  }

 private:
  MultiFixture& fixture_;
};
NetworkConfig multiple(bool indirect_mode, size_t ports = 2) {
  auto cfg = indirect_mode ? indirect() : config();
  const auto model = cfg.ifs_[0];
  const auto rx_mr = cfg.mrs_.at("RX"), tx_mr = cfg.mrs_.at("TX");
  cfg.ifs_.clear();
  cfg.mrs_.clear();
  cfg.tx_meta_buffers_ = 16;
  auto cores = cpus();
  for (size_t p = 0; p < ports; ++p) {
    auto port = model;
    port.name_ = "port" + std::to_string(p);
    port.address_ = "mgbe" + std::to_string(p) + "_0";
    port.rx_.queues_.clear();
    port.tx_.queues_.clear();
    for (size_t q = 0; q < 4; ++q) {
      auto rx = model.rx_.queues_[0];
      auto tx = model.tx_.queues_[0];
      rx.common_.id_ = tx.common_.id_ = q;
      rx.common_.name_ = "rx" + std::to_string(q);
      tx.common_.name_ = "tx" + std::to_string(q);
      if (indirect_mode)
        rx.common_.cpu_core_ = tx.common_.cpu_core_ = std::to_string(cores[q % cores.size()]);
      auto r = rx_mr, t = tx_mr;
      r.name_ = "p" + std::to_string(p) + "q" + std::to_string(q) + "rx";
      t.name_ = "p" + std::to_string(p) + "q" + std::to_string(q) + "tx";
      rx.common_.mrs_ = {r.name_};
      tx.common_.mrs_ = {t.name_};
      cfg.mrs_[r.name_] = r;
      cfg.mrs_[t.name_] = t;
      port.rx_.queues_.push_back(rx);
      port.tx_.queues_.push_back(tx);
    }
    cfg.ifs_.push_back(port);
  }
  assert(validate_network_config(cfg));
  return cfg;
}
FlowConfig udp_flow(unsigned queue = 1) {
  FlowConfig f{};
  f.id_ = 71;
  f.action_.type_ = FlowType::QUEUE;
  f.action_.id_ = queue;
  f.match_.type_ = FlowMatchType::IPV4_UDP;
  f.match_.udp_dst_ = 9000;
  return f;
}
std::array<uint8_t, 128> udp_packet(unsigned ihl = 5, unsigned port = 9000) {
  std::array<uint8_t, 128> p{};
  p[0] = 2;
  p[12] = 8;
  p[14] = 0x40 | ihl;
  p[23] = 17;
  p[14 + ihl * 4 + 2] = port >> 8;
  p[14 + ihl * 4 + 3] = port;
  return p;
}
NetworkConfig isolated(bool indirect_mode) {
  auto cfg = multiple(indirect_mode, 1);
  auto& port = cfg.ifs_[0];
  for (const auto& name : port.rx_.queues_.back().common_.mrs_) cfg.mrs_.erase(name);
  for (const auto& name : port.tx_.queues_.back().common_.mrs_) cfg.mrs_.erase(name);
  port.rx_.queues_.pop_back();
  port.tx_.queues_.pop_back();
  port.rx_.flow_isolation_ = true;
  port.rx_.flows_ = {udp_flow()};
  cfg.common_.master_core_ = cpus()[0];
  if (indirect_mode)
    for (auto& q : port.rx_.queues_) q.common_.batch_size_ = 1;
  assert(validate_network_config(cfg));
  return cfg;
}
void automatic_tap(bool indirect_mode) {
  auto cfg = isolated(indirect_mode);
  MultiFixture f;
  MultiEngine engine(f);
  assert(engine.set_config_and_initialize(cfg));
  assert(f.programs[0].count && f.programs[0].entries[f.programs[0].count - 1].channel == 0);
  // The private DMA channel is serviced without any application polling.
  auto& private_queue = *f.ports[0][0];
  const auto packet = udp_packet(5, 9001);
  std::copy_n(packet.data(), 60, private_queue.rx_pool.data());
  __atomic_store_n(&private_queue.rx[0].word[3], htole32(first_last | 60), __ATOMIC_RELEASE);
  std::array<uint8_t, 1514> kernel_packet{};
  ssize_t size = 0;
  until([&] {
    size = recv(f.tap_peer[0], kernel_packet.data(), kernel_packet.size(), 0);
    return size >= 0;
  });
  assert(size == 60 && !memcmp(packet.data(), kernel_packet.data(), size));
  until([&] { return flags(private_queue.rx[0]) & own; });
  assert(send(f.tap_peer[0], kernel_packet.data(), size, 0) == size);
  until([&] { return flags(private_queue.tx[0]) & own; });
  assert(!memcmp(packet.data(), private_queue.tx_pool.data(), size));
  complete(private_queue.tx[0]);
  // Only the configured application channel is visible, including flow IDs.
  auto& app = *f.ports[0][2];
  const auto matched = udp_packet();
  std::copy_n(matched.data(), 60, app.rx_pool.data());
  __atomic_store_n(&app.rx[0].word[3], htole32(first_last | 60), __ATOMIC_RELEASE);
  BurstParams* b = nullptr;
  until([&] { return engine.get_rx_burst(&b, 0, 1) == Status::SUCCESS; });
  assert(engine.get_packet_flow_id(b, 0) == 71);
  engine.free_rx_burst(b);
  assert(engine.get_rx_burst(&b, 0, 3) == Status::INVALID_PARAMETER);
  assert(engine.wait_for_tx_idle(3000) == Status::SUCCESS);
  __atomic_store_n(&private_queue.status.state, MGBE_PMD_FAULT, __ATOMIC_RELEASE);
  until([&] { return engine.get_rx_burst(&b, 0, 0) == Status::INTERNAL_ERROR; });
  engine.shutdown();
  assert(f.opened == f.closed);
  // Parser/TAP creation failures close the acquired device with no worker leaks.
  for (bool tap_failure : {false, true}) {
    MultiFixture bad;
    bad.fail_tap = tap_failure;
    bad.fail_flows = !tap_failure;
    MultiEngine failing(bad);
    assert(!failing.set_config_and_initialize(cfg));
    assert(bad.opened == bad.closed);
  }
}
void isolation_capacity() {
  auto cfg = multiple(false, 1);
  cfg.ifs_[0].rx_.flow_isolation_ = true;
  cfg.ifs_[0].rx_.flows_ = {udp_flow()};
  MultiFixture f;
  MultiEngine engine(f);
  assert(!engine.set_config_and_initialize(cfg));
  assert(!f.opened[0]);  // Capacity rejection must precede device acquisition.
  cfg.ifs_[0].rx_.flow_isolation_ = false;
  assert(engine.set_config_and_initialize(cfg));  // Four application queues still work.
  assert(f.tap_peer[0] == -1);
  engine.shutdown();
  cfg = isolated(false);
  cfg.ifs_[0].rx_.flows_.clear();
  assert(engine.set_config_and_initialize(cfg));  // Empty isolation routes everything to TAP.
  assert(f.programs[0].count == 1 && f.programs[0].entries[0].channel == 0);
  engine.shutdown();
}
void flow_fields() {
  auto port = config().ifs_[0];
  port.rx_.flows_ = {udp_flow(0)};
  auto matches = [&](const auto& packet, size_t size) {
    const auto rules = build_mgbe_flows(port);
    return std::any_of(rules.begin(), rules.end(),
                       [&](const auto& r) { return mgbe::flow_matches(r, packet.data(), size); });
  };
  for (unsigned ihl = 5; ihl <= 15; ++ihl) {
    auto packet = udp_packet(ihl);
    assert(matches(packet, 128));
    packet[21] = 1;  // Noninitial IPv4 fragments have no transport ports.
    assert(!matches(packet, 128));
    packet[21] = 0;
    assert(!matches(packet, 34));
    assert(!matches(udp_packet(ihl, 9001), 128));
  }
  // A UDP-port rule selects IPv4/UDP. Other IP protocols/families
  // and VLAN-encapsulated traffic must miss these rules.
  auto tcp = udp_packet();
  tcp[23] = 6;
  assert(!matches(tcp, tcp.size()));
  std::array<uint8_t, 128> ipv6{};
  ipv6[12] = 0x86;
  ipv6[13] = 0xdd;
  ipv6[14] = 0x60;
  ipv6[20] = 17;
  ipv6[53] = 1;
  ipv6[56] = 9000 >> 8;
  ipv6[57] = 9000 & 255;
  assert(!matches(ipv6, 128));
  auto tagged = udp_packet();
  std::copy_backward(tagged.begin() + 12, tagged.begin() + 124, tagged.end());
  tagged[12] = 0x81;
  tagged[13] = 0;
  tagged[14] = 0xa0;
  tagged[15] = 37;
  assert(!matches(tagged, 128));
  auto& m = port.rx_.flows_[0].match_;
  m.ipv4_src_ = inet_addr("192.0.2.2");
  m.ipv4_dst_ = inet_addr("192.0.2.1");
  m.udp_src_ = 10000;
  m.ipv4_len_ = 114;
  auto addressed = udp_packet();
  std::memcpy(addressed.data() + 26, &m.ipv4_src_, 4);
  std::memcpy(addressed.data() + 30, &m.ipv4_dst_, 4);
  addressed[34] = 10000 >> 8;
  addressed[35] = 10000 & 255;
  addressed[17] = 114;
  assert(matches(addressed, 128));
  for (const unsigned offset : {17U, 29U, 33U, 35U}) {
    addressed[offset] ^= 1;
    assert(!matches(addressed, 128));
    addressed[offset] ^= 1;
  }
  m.udp_src_ = m.udp_dst_ = 0;
  for (uint8_t protocol : {uint8_t(6), uint8_t(1)}) {
    addressed[23] = protocol;
    assert(matches(addressed, 128));  // IP-only criteria leave the protocol wildcard.
  }
  addressed[33] ^= 1;
  assert(!matches(addressed, 128));
  addressed[33] ^= 1;
  m = {};
  m.ethernet_match_.match_dst_ = true;
  std::copy_n(addressed.begin(), 6, m.ethernet_match_.dst_.begin());
  addressed[13] = 6;  // MAC-only criteria also accept ARP.
  assert(matches(addressed, 128));
  m = {};
  m.type_ = FlowMatchType::FLEX_ITEM;
  port.rx_.flex_items_.push_back({"tag", 9, 9000, 3});
  m.flex_item_match_.flex_item_id_ = 9;
  m.flex_item_match_.val_ = 0x12345678;
  m.flex_item_match_.mask_ = 0xffff00ff;
  auto p = udp_packet();
  p[45] = 0x12;
  p[46] = 0x34;
  p[47] = 0xff;
  p[48] = 0x78;
  assert(matches(p, 128));
  p[46] ^= 1;
  assert(!matches(p, 128));
  m = {};
  m.type_ = FlowMatchType::ECPRI;
  m.ecpri_match_.match_msg_type_ = m.ecpri_match_.match_id_ = true;
  m.ecpri_match_.msg_type_ = 0;
  m.ecpri_match_.id_ = 0x1234;
  p = {};
  p[12] = 0xae;
  p[13] = 0xfe;
  p[18] = 0x12;
  p[19] = 0x34;
  assert(matches(p, 60));
  p[19] ^= 1;
  assert(!matches(p, 60));
}
void shared_flow_yaml() {
  std::ifstream input(MGBE_TEST_CONFIG);
  const std::string base((std::istreambuf_iterator<char>(input)), {});
  auto parse = [&](const std::string& match, NetworkConfig& cfg) {
    auto text = base;
    const auto at = text.find("        rx:\n");
    assert(at != std::string::npos);
    text.insert(at + 12,
                "          flow_isolation: true\n          flows:\n"
                "            - name: selected\n              id: 71\n"
                "              action: {type: queue, id: 0}\n              match: " +
                    match + "\n");
    return parse_network_config_from_yaml_string(text, cfg);
  };
  NetworkConfig cfg{};
  assert(parse("{ipv4_src: '192.0.2.2', ipv4_dst: '192.0.2.1', "
               "udp_src: 10000, udp_dst: 9000, ipv4_len: 46}",
               cfg) == Status::SUCCESS);
  const auto& match = cfg.ifs_[0].rx_.flows_[0].match_;
  assert(match.type_ == FlowMatchType::IPV4_UDP && match.udp_src_ == 10000 &&
         match.udp_dst_ == 9000 && match.ipv4_src_ == inet_addr("192.0.2.2") &&
         match.ipv4_dst_ == inet_addr("192.0.2.1") && match.ipv4_len_ == 46);
  assert(validate_network_config(cfg) && validate_mgbe_config(cfg));
  auto other_engine = cfg;
  other_engine.common_.engine_type = EngineType::IBVERBS;
  other_engine.common_.engine = EngineType::IBVERBS;
  assert(validate_network_config(other_engine));
  for (const auto* invalid :
       {"{network: {version: 4, protocol: udp, dst_port: 9000}}", "{ipv6_dst: '2001:db8::1'}",
        "{tcp_dst: 9000}", "{vlan_id: 37}", "{udp_dst: 65536}", "{ipv4_dst: '::1'}"})
    assert(parse(invalid, cfg) != Status::SUCCESS);
}
void multiple_direct_owners() {
  MultiFixture fixture;
  MultiEngine engine(fixture);
  assert(engine.set_config_and_initialize(multiple(false)));
  std::vector<std::thread> owners;
  for (int p = 0; p < 2; ++p)
    for (int q = 0; q < 4; ++q) {
      owners.emplace_back([&, p, q] {
        auto& f = *fixture.ports[p][q];
        for (size_t seq = 0; seq < 128; ++seq) {
          BurstParams* tx = nullptr;
          until([&] {
            tx = engine.create_tx_burst_params();
            return tx;
          });
          set_header(tx, p, q, 1, 1);
          assert(engine.get_tx_packet_burst(tx) == Status::SUCCESS);
          assert(engine.set_packet_lengths(tx, 0, {60}) == Status::SUCCESS);
          assert(engine.get_packet_ptr(tx, 0) == f.tx_pool.data() + seq % 64 * 2048);
          assert(engine.send_tx_burst(tx) == Status::SUCCESS);
          assert(flags(f.tx[seq % 64]) & own);
          complete(f.tx[seq % 64]);
          f.receive(seq % 64);
          BurstParams* rx = nullptr;
          assert(engine.get_rx_burst(&rx, p, q) == Status::SUCCESS);
          assert(rx->hdr.hdr.port_id == p && rx->hdr.hdr.q_id == q);
          assert(engine.get_packet_ptr(rx, 0) == f.rx_pool.data() + seq % 64 * 2048);
          engine.free_rx_burst(rx);
        }
      });
    }
  for (auto& thread : owners) thread.join();
  // The main thread drains completed direct queues after their owners exit.
  assert(engine.wait_for_tx_idle(1000) == Status::SUCCESS);
  engine.shutdown();
  assert(fixture.closed[0] == 1 && fixture.closed[1] == 1);
}
void multiple_indirect_queues() {
  MultiFixture fixture;
  MultiEngine engine(fixture);
  assert(engine.set_config_and_initialize(multiple(true)));
  std::array<BurstParams*, 2> held{};
  for (int repeat = 0; repeat < 2; ++repeat) {
    for (int p = 0; p < 2; ++p)
      for (int q = 0; q < 4; ++q) {
        auto& f = *fixture.ports[p][q];
        for (size_t i = repeat * 4; i < size_t(repeat * 4 + 4); ++i) f.receive(i);
        BurstParams* rx = nullptr;
        until([&] { return engine.get_rx_burst(&rx, p, q) == Status::SUCCESS; });
        assert(rx->hdr.hdr.port_id == p && rx->hdr.hdr.q_id == q && rx->hdr.hdr.num_pkts == 4);
        if (!p && !q)
          held[repeat] = rx;
        else
          engine.free_rx_burst(rx);
        auto* tx = engine.create_tx_burst_params();
        assert(tx);
        set_header(tx, p, q, 8, 1);
        assert(engine.get_tx_packet_burst(tx) == Status::SUCCESS);
        const int original = tx->hdr.hdr.q_id;
        tx->hdr.hdr.q_id = (original + 1) % 4;
        assert(engine.send_tx_burst(tx) == Status::INVALID_PARAMETER);
        tx->hdr.hdr.q_id = original;
        for (int i = 0; i < 8; ++i)
          assert(engine.set_packet_lengths(tx, i, {60}) == Status::SUCCESS);
        assert(engine.send_tx_burst(tx) == Status::SUCCESS);
        until([&] { return flags(f.tx[repeat * 8 + 7]) & own; });
        for (int i = repeat * 8; i < repeat * 8 + 8; ++i) complete(f.tx[i]);
      }
  }
  // Exhausted queue-zero RX metadata has not stopped the seven other queues.
  assert(!(flags(fixture.ports[0][0]->rx[7]) & own));
  engine.free_rx_burst(held[1]);
  assert(!(flags(fixture.ports[0][0]->rx[4]) & own));
  engine.free_rx_burst(held[0]);
  until([&] { return flags(fixture.ports[0][0]->rx[7]) & own; });
  assert(engine.wait_for_tx_idle(3000) == Status::SUCCESS);
  // A full SQ and exhausted payload pool on one channel do not block another.
  auto* full = engine.create_tx_burst_params();
  assert(full);
  set_header(full, 0, 0, 64, 1);
  assert(engine.get_tx_packet_burst(full) == Status::SUCCESS);
  for (int i = 0; i < 64; ++i) assert(engine.set_packet_lengths(full, i, {60}) == Status::SUCCESS);
  assert(engine.send_tx_burst(full) == Status::SUCCESS);
  auto& blocked = *fixture.ports[0][0];
  until([&] { return flags(blocked.tx[14]) & own; });
  auto* unavailable = engine.create_tx_burst_params();
  assert(unavailable);
  set_header(unavailable, 0, 0, 1, 1);
  assert(engine.get_tx_packet_burst(unavailable) == Status::NO_FREE_PACKET_BUFFERS);
  engine.free_tx_burst(unavailable);
  auto* other = engine.create_tx_burst_params();
  assert(other);
  set_header(other, 0, 1, 1, 1);
  assert(engine.get_tx_packet_burst(other) == Status::SUCCESS);
  assert(engine.set_packet_lengths(other, 0, {60}) == Status::SUCCESS);
  assert(engine.send_tx_burst(other) == Status::SUCCESS);
  auto& progressing = *fixture.ports[0][1];
  until([&] { return flags(progressing.tx[16]) & own; });
  complete(progressing.tx[16]);
  assert(engine.wait_for_tx_idle(0) == Status::NOT_READY);
  for (size_t i = 16; i < 79; ++i) complete(blocked.tx[i % 64]);
  until([&] { return flags(blocked.tx[15]) & own; });
  complete(blocked.tx[15]);
  assert(engine.wait_for_tx_idle(3000) == Status::SUCCESS);
  engine.shutdown();
  fixture.fail_second_start = true;
  assert(!engine.set_config_and_initialize(multiple(true)));
  assert(fixture.opened == fixture.closed);
}
void multiple_validation() {
  const std::function<void(NetworkConfig&)> invalid[] = {
      [](auto& c) { c.ifs_[0].rx_.queues_[1].common_.id_ = 0; },
      [](auto& c) { c.ifs_[0].tx_.queues_[3].common_.id_ = 4; },
      [](auto& c) { c.ifs_[0].tx_.queues_.pop_back(); },
      [](auto& c) { c.ifs_[1].address_ = c.ifs_[0].address_; },
      [](auto& c) { c.mrs_.at("p0q1rx").num_bufs_ = MGBE_PMD_MAX_POOL + 1; },
      [](auto& c) {
        c.ifs_[0].rx_.queues_[1].common_.mrs_ = c.ifs_[0].rx_.queues_[0].common_.mrs_;
      },
      [](auto& c) { c.ifs_[1].tx_.queues_[1].common_.cpu_core_ = "1junk"; },
  };
  for (const auto& change : invalid) {
    auto cfg = multiple(true);
    change(cfg);
    MultiFixture f;
    MultiEngine engine(f);
    assert(!engine.set_config_and_initialize(cfg));
    for (auto n : f.opened) assert(!n);
  }
}
void worker_fault_and_affinity_failure() {
  Fixture f;
  TestEngine engine(f);
  assert(engine.set_config_and_initialize(indirect()));
  auto* pending = batched_tx(engine, 4);
  __atomic_store_n(&f.status.state, MGBE_PMD_FAULT, __ATOMIC_RELEASE);
  BurstParams* rx = nullptr;
  until([&] { return engine.get_rx_burst(&rx, 0, 0) == Status::INTERNAL_ERROR; });
  assert(engine.send_tx_burst(pending) == Status::INTERNAL_ERROR);
  engine.free_tx_burst(pending);
  engine.shutdown();
  assert(f.closed == 1);
  __atomic_store_n(&f.status.state, MGBE_PMD_RUNNING, __ATOMIC_RELEASE);
  assert(engine.set_config_and_initialize(indirect()));
  engine.shutdown();
  assert(f.closed == 2);
  auto cfg = indirect();
  cfg.ifs_[0].rx_.queues_[0].common_.cpu_core_ = std::to_string(CPU_SETSIZE - 1);
  assert(!engine.set_config_and_initialize(cfg));  // Missing CPU: stop DMA and join.
  assert(f.opened == f.closed);
}
void partial_failure() {
  Fixture f;
  f.fail_start = true;
  TestEngine engine(f);
  assert(!engine.set_config_and_initialize(config()));
  assert(f.opened == 1 && f.closed == 1);
  f.fail_start = false;
  assert(engine.set_config_and_initialize(config()));
  engine.shutdown();
  assert(f.closed == 2);
}
}  // namespace
int main() {
  independent_pool_capacities();
  retained_rx_with_spare_pool(false);
  retained_rx_with_spare_pool(true);
  indirect_tx_pool_exhaustion();
  external_memory_rejected_before_acquisition();
  tap_retries_tx_pressure();
  isolation_capacity();
  flow_fields();
  shared_flow_yaml();
  automatic_tap(false);
  automatic_tap(true);
  validation();
  rx_ownership();
  empty_poll_reuse();
  metadata_address_validation();
  idle_tx_reclamation_owner();
  tx_ownership_and_headers();
  partial_failure();
  indirect_rx(false);
  indirect_rx(true);
  indirect_rx_timeout_and_mixed();
  indirect_tx(false);
  indirect_tx(true);
  concurrent_indirect_tx();
  worker_fault_and_affinity_failure();
  multiple_validation();
  multiple_direct_owners();
  multiple_indirect_queues();
}
