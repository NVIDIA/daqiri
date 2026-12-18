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

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <memory>
#include <poll.h>
#include <sched.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#include "src/engines/socket/daqiri_socket_engine.h"
#if DAQIRI_ENGINE_RDMA
#include "src/engines/rdma/daqiri_rdma_engine.h"
#endif

namespace daqiri {

class SocketEngineQueueTestPeer {
 public:
  static bool finish_runtime_tcp_send(uintptr_t id) {
    auto& engine = static_cast<SocketEngine&>(EngineFactory::get_active_engine());
    const auto socket = engine.find_runtime_socket(id);
    return socket && socket->tcp && ::shutdown(socket->fd, SHUT_WR) == 0;
  }

  static bool runtime_tcp_has_queued_data_at_eof(uintptr_t id) {
    auto& engine = static_cast<SocketEngine&>(EngineFactory::get_active_engine());
    const auto socket = engine.find_runtime_socket(id);
    if (!socket || !socket->tcp) {
      return false;
    }
    const auto& queue = socket->tcp->rx_queue;
    std::lock_guard<std::mutex> lock(queue->mutex);
    return queue->end_of_stream && queue->queued_packets != 0;
  }

  static bool runtime_udp_queue_full(uintptr_t id) {
    auto& engine = static_cast<SocketEngine&>(EngineFactory::get_active_engine());
    const auto socket = engine.find_runtime_socket(id);
    if (!socket || !socket->udp) {
      return false;
    }
    const auto& queue = socket->udp->rx_queue_state;
    std::lock_guard<std::mutex> lock(queue->mutex);
    return queue->queued_packets == queue->max_packets;
  }

  static bool roce_tx_timestamps() {
#if DAQIRI_ENGINE_RDMA
    class TimestampRdmaEngine : public RdmaEngine {
     public:
      Status request_packet_tx_timestamp(BurstParams*, int idx, TxTimestampId* id) override {
        *id = 123 + idx;
        return Status::SUCCESS;
      }
      Status get_packet_tx_timestamp(TxTimestampId id, uint64_t* ns) override {
        *ns = id * 1000;
        return Status::SUCCESS;
      }
      Status release_tx_timestamp(TxTimestampId id) override {
        return id == 125 ? Status::SUCCESS : Status::INVALID_PARAMETER;
      }
    };
    SocketEngine engine;
    engine.cfg_.common_.stream_type = StreamType::SOCKET;
    engine.cfg_.common_.protocol = SocketProtocol::ROCE;
    engine.roce_engine_ = std::make_unique<TimestampRdmaEngine>();
    BurstParams burst{};
    TxTimestampId id = 0;
    uint64_t ns = 0;
    return engine.request_packet_tx_timestamp(&burst, 2, &id) == Status::SUCCESS && id == 125 &&
           engine.get_packet_tx_timestamp(id, &ns) == Status::SUCCESS && ns == 125000 &&
           engine.release_tx_timestamp(id) == Status::SUCCESS;
#else
    return true;
#endif
  }

  static bool tcp_registration_checks_affinity(int cpu_core, bool expect_success) {
    SocketEngine engine;
    engine.running_.store(true);
    auto endpoint = std::make_unique<SocketEngine::EndpointState>();
    endpoint->port = 0;
    endpoint->rx_cpu_core = cpu_core;
    engine.endpoints_.push_back(std::move(endpoint));
    auto queue = std::make_shared<SocketEngine::RxQueueState>();
    int fds[2] = {-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
      return false;
    }
    auto connection = engine.register_connection(fds[0], 0, 0, -1, false, false, queue, true);
    bool correct = expect_success ? connection != nullptr : connection == nullptr;
    if (connection != nullptr) {
      cpu_set_t actual;
      CPU_ZERO(&actual);
      correct = correct && connection->rx_start_complete && connection->rx_start_success &&
                pthread_getaffinity_np(connection->rx_thread.native_handle(), sizeof(actual),
                                       &actual) == 0 &&
                (cpu_core < 0 || (CPU_COUNT(&actual) == 1 && CPU_ISSET(cpu_core, &actual)));
    } else {
      uint8_t byte = 0;
      correct = correct && engine.connections_.empty() &&
                ::recv(fds[1], &byte, sizeof(byte), MSG_DONTWAIT) == 0;
    }
    engine.running_.store(false);
    engine.close_all_connections();
    ::close(fds[1]);
    return correct;
  }

  static bool tcp_device_receive_error_is_connection_local() {
    SocketEngine engine;
    engine.cfg_.common_.protocol = SocketProtocol::TCP;
    engine.running_.store(true);

    auto endpoint = std::make_unique<SocketEngine::EndpointState>();
    const auto queue = std::make_shared<SocketEngine::RxQueueState>();
    endpoint->rx_queue_state = queue;
    engine.endpoints_.push_back(std::move(endpoint));

    auto failed = std::make_shared<SocketEngine::ConnectionState>();
    failed->conn_id = 1;
    failed->rx_queue = queue;
    failed->running.store(true);
    engine.connections_.emplace(failed->conn_id, failed);

    auto healthy = std::make_shared<SocketEngine::ConnectionState>();
    healthy->conn_id = 2;
    healthy->rx_queue = queue;
    healthy->running.store(true);
    engine.connections_.emplace(healthy->conn_id, healthy);

    // A closed pipe writer wakes poll and makes recvmsg fail before DMA-BUF access.
    int fds[2];
    if (::pipe(fds) != 0) {
      return false;
    }
    failed->fd = fds[0];
    ::close(fds[1]);
    engine.tcp_device_rx_loop(*failed, *engine.endpoints_.front(), true);

    BurstParams* burst = nullptr;
    return engine.get_rx_burst(&burst, failed->conn_id, false) == Status::GENERIC_FAILURE &&
           engine.get_rx_burst(&burst, healthy->conn_id, false) == Status::NULL_PTR &&
           engine.get_rx_burst(&burst, 0, 0) == Status::NULL_PTR;
  }

  static bool idle_connection_does_not_reserve_capacity() {
    SocketEngine engine;
    engine.running_.store(true);

    auto queue = std::make_shared<SocketEngine::RxQueueState>();
    queue->max_packets = 1;

    int idle_fds[2] = {-1, -1};
    int active_fds[2] = {-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, idle_fds) != 0 ||
        ::socketpair(AF_UNIX, SOCK_STREAM, 0, active_fds) != 0) {
      if (idle_fds[0] >= 0) {
        ::close(idle_fds[0]);
      }
      if (idle_fds[1] >= 0) {
        ::close(idle_fds[1]);
      }
      return false;
    }

    auto idle = std::make_shared<SocketEngine::ConnectionState>();
    idle->fd = idle_fds[0];
    idle->conn_id = 1;
    idle->rx_queue = queue;
    idle->running.store(true);
    std::thread idle_thread(&SocketEngine::tcp_rx_loop, &engine, idle);

    // Give the idle receiver time to block. The old implementation reserved
    // the only queue slot before entering recv() and starved the active peer.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    auto active = std::make_shared<SocketEngine::ConnectionState>();
    active->fd = active_fds[0];
    active->conn_id = 2;
    active->rx_queue = queue;
    active->running.store(true);
    std::thread active_thread(&SocketEngine::tcp_rx_loop, &engine, active);

    constexpr uint8_t payload = 42;
    const bool sent = ::send(active_fds[1], &payload, sizeof(payload), 0) == sizeof(payload);

    BurstParams* received = nullptr;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (sent && std::chrono::steady_clock::now() < deadline && received == nullptr) {
      if (engine.pop_rx_burst(queue, &received) != Status::SUCCESS) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }

    engine.running_.store(false);
    {
      std::lock_guard<std::mutex> lock(queue->mutex);
      idle->running.store(false);
      active->running.store(false);
    }
    queue->capacity_cv.notify_all();
    ::shutdown(idle_fds[1], SHUT_RDWR);
    ::shutdown(active_fds[1], SHUT_RDWR);
    ::close(idle_fds[1]);
    ::close(active_fds[1]);
    idle_thread.join();
    active_thread.join();

    const bool correct_payload = received != nullptr && received->hdr.hdr.num_pkts == 1 &&
                                 received->pkt_lens[0][0] == sizeof(payload) &&
                                 *reinterpret_cast<uint8_t*>(received->pkts[0][0]) == payload;
    engine.free_all_packets(received);
    engine.free_rx_burst(received);
    return sent && correct_payload;
  }

  static bool bounded_queue_blocks_until_pop() {
    SocketEngine engine;
    engine.running_.store(true);

    auto queue = std::make_shared<SocketEngine::RxQueueState>();
    queue->max_packets = 1;
    auto* queued_burst = new BurstParams{};
    queued_burst->hdr.hdr.num_pkts = 1;
    engine.push_rx_burst(queue, queued_burst);

    std::atomic<bool> connection_running{true};
    auto reservation = std::async(std::launch::async, [&] {
      return engine.reserve_rx_packets(queue, 1, &connection_running);
    });

    const bool initially_blocked =
        reservation.wait_for(std::chrono::milliseconds(100)) == std::future_status::timeout;

    BurstParams* popped_burst = nullptr;
    const bool popped = engine.pop_rx_burst(queue, &popped_burst) == Status::SUCCESS &&
                        popped_burst == queued_burst;
    if (!popped) {
      {
        std::lock_guard<std::mutex> lock(queue->mutex);
        connection_running.store(false);
      }
      queue->capacity_cv.notify_all();
    }

    bool reservation_ready =
        reservation.wait_for(std::chrono::seconds(1)) == std::future_status::ready;
    if (!reservation_ready) {
      {
        std::lock_guard<std::mutex> lock(queue->mutex);
        connection_running.store(false);
      }
      queue->capacity_cv.notify_all();
      reservation_ready =
          reservation.wait_for(std::chrono::seconds(1)) == std::future_status::ready;
    }
    const size_t reserved = reservation_ready ? reservation.get() : 0;
    if (reserved > 0) {
      engine.cancel_rx_packet_reservation(queue, reserved);
    }
    engine.running_.store(false);
    engine.free_rx_burst(popped_burst);
    return initially_blocked && popped && reserved == 1 && queue->bursts.empty() &&
           queue->queued_packets == 0 && queue->reserved_packets == 0;
  }

  static bool shutdown_wakes_blocked_receiver() {
    SocketEngine engine;
    engine.running_.store(true);

    auto queue = std::make_shared<SocketEngine::RxQueueState>();
    queue->max_packets = 1;
    auto* queued_burst = new BurstParams{};
    queued_burst->hdr.hdr.num_pkts = 1;
    engine.push_rx_burst(queue, queued_burst);

    std::atomic<bool> connection_running{true};
    auto reservation = std::async(std::launch::async, [&] {
      return engine.reserve_rx_packets(queue, 1, &connection_running);
    });

    const bool initially_blocked =
        reservation.wait_for(std::chrono::milliseconds(100)) == std::future_status::timeout;

    {
      std::lock_guard<std::mutex> lock(queue->mutex);
      connection_running.store(false);
    }
    queue->capacity_cv.notify_all();
    const bool stopped =
        reservation.wait_for(std::chrono::seconds(1)) == std::future_status::ready &&
        reservation.get() == 0;

    BurstParams* popped_burst = nullptr;
    engine.pop_rx_burst(queue, &popped_burst);
    engine.running_.store(false);
    engine.free_rx_burst(popped_burst);
    return initially_blocked && stopped;
  }

  static bool udp_queue_is_bounded_by_packet_capacity() {
    SocketEngine engine;
    engine.running_.store(true);

    auto queue = std::make_shared<SocketEngine::RxQueueState>();
    queue->max_packets = 4;

    int fds[2] = {-1, -1};
    if (::socketpair(AF_UNIX, SOCK_DGRAM, 0, fds) != 0) {
      return false;
    }

    auto endpoint = std::make_unique<SocketEngine::EndpointState>();
    endpoint->if_index = 0;
    endpoint->udp_fd = fds[0];
    endpoint->rx_batch_size = 3;
    endpoint->max_packet_size = 64;
    endpoint->socket_cfg.mode_ = SocketMode::CLIENT;
    endpoint->rx_queue_state = queue;
    auto* endpoint_ptr = endpoint.get();
    engine.endpoints_.push_back(std::move(endpoint));

    constexpr uint8_t payload = 42;
    int sent = 0;
    for (int i = 0; i < 256; ++i) {
      if (::send(fds[1], &payload, sizeof(payload), MSG_DONTWAIT) == sizeof(payload)) {
        ++sent;
      }
    }

    // Pre-fill the socket so the first recvmmsg() deterministically creates a
    // multi-packet burst, then start the receiver and let it reach capacity.
    std::thread rx_thread(&SocketEngine::udp_rx_loop, &engine, 0);

    bool reached_capacity = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (std::chrono::steady_clock::now() < deadline) {
      {
        std::lock_guard<std::mutex> lock(queue->mutex);
        reached_capacity = queue->queued_packets == queue->max_packets;
      }
      if (reached_capacity) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    bool bounded = false;
    {
      std::lock_guard<std::mutex> lock(queue->mutex);
      bounded = queue->queued_packets + queue->reserved_packets <= queue->max_packets;
    }

    // Draining the first three-packet burst must wake the receiver. It should
    // consume exactly the three newly available slots and stop at the bound.
    const uint64_t packets_before_pop = engine.rx_pkts_.load();
    BurstParams* resumed_burst = nullptr;
    const bool popped_multi_packet_burst =
        engine.pop_rx_burst(queue, &resumed_burst) == Status::SUCCESS &&
        resumed_burst->hdr.hdr.num_pkts > 1;
    engine.free_all_packets(resumed_burst);
    engine.free_rx_burst(resumed_burst);

    bool resumed_at_capacity = false;
    const auto resume_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (std::chrono::steady_clock::now() < resume_deadline) {
      {
        std::lock_guard<std::mutex> lock(queue->mutex);
        resumed_at_capacity = engine.rx_pkts_.load() > packets_before_pop &&
                              queue->queued_packets == queue->max_packets &&
                              queue->reserved_packets == 0;
      }
      if (resumed_at_capacity) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    engine.running_.store(false);
    queue->capacity_cv.notify_all();
    ::shutdown(fds[0], SHUT_RDWR);
    ::close(fds[0]);
    endpoint_ptr->udp_fd = -1;
    rx_thread.join();
    ::close(fds[1]);

    BurstParams* burst = nullptr;
    while (engine.pop_rx_burst(queue, &burst) == Status::SUCCESS) {
      engine.free_all_packets(burst);
      engine.free_rx_burst(burst);
      burst = nullptr;
    }
    engine.endpoints_.clear();

    return sent > static_cast<int>(queue->max_packets) && reached_capacity && bounded &&
           popped_multi_packet_burst && resumed_at_capacity && queue->queued_packets == 0 &&
           queue->reserved_packets == 0;
  }
};

}  // namespace daqiri

namespace {

using namespace daqiri;
using namespace std::chrono_literals;

std::string deferred_config(const char* scheme) {
  return std::string(R"yaml(daqiri:
  cfg:
    version: 1
    stream_type: socket
    master_core: -1
    memory_regions:
      - {name: DATA, kind: host, affinity: 0, num_bufs: 1, buf_size: 2048}
    interfaces:
      - name: runtime
        address: 127.0.0.1
        socket_config:
          mode: deferred
          local_addr: )yaml") +
         scheme + R"yaml(://127.0.0.1
        rx:
          queues:
            - {name: RX, id: 0, cpu_core: -1, batch_size: 1, memory_regions: [DATA]}
)yaml";
}

template <typename Predicate>
bool wait_until(Predicate ready) {
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  do {
    if (ready()) {
      return true;
    }
    std::this_thread::sleep_for(1ms);
  } while (std::chrono::steady_clock::now() < deadline);
  return false;
}

bool send_byte(uintptr_t conn_id, char value) {
  auto* burst = create_tx_burst_params();
  set_num_packets(burst, 1);
  set_connection_id(burst, conn_id);
  if (get_tx_packet_burst(burst) != Status::SUCCESS) {
    free_tx_burst(burst);
    return false;
  }
  *static_cast<char*>(get_packet_ptr(burst, 0)) = value;
  set_packet_lengths(burst, 0, {1});
  return send_tx_burst(burst) == Status::SUCCESS;
}

void free_received(BurstParams* burst) {
  free_all_packets_and_burst_rx(burst);
}

using ReceivedBurst = std::unique_ptr<BurstParams, decltype(&free_received)>;

ReceivedBurst receive_burst(uintptr_t conn_id) {
  BurstParams* burst = nullptr;
  wait_until([&] { return get_rx_burst(&burst, conn_id, false) == Status::SUCCESS; });
  return ReceivedBurst(burst, &free_received);
}

bool contains_byte(const ReceivedBurst& burst, uintptr_t conn_id, char value) {
  return burst && get_connection_id(burst.get()) == conn_id &&
         get_packet_length(burst.get(), 0) == 1 &&
         *static_cast<const char*>(get_packet_ptr(burst.get(), 0)) == value;
}

struct ShutdownOnExit {
  ~ShutdownOnExit() {
    daqiri::shutdown();
  }
};

bool runtime_udp_lifecycle() {
  if (daqiri_init_from_yaml_string(deferred_config("udp")) != Status::SUCCESS) {
    return false;
  }
  const ShutdownOnExit cleanup;
  uintptr_t first = 0, second = 0, other = 0;
  uint16_t first_port = 0, second_port = 0, other_port = 0;
  if (socket_bind_udp("", 0, &first, &first_port) != Status::SUCCESS ||
      socket_bind_udp("", 0, &second, &second_port) != Status::SUCCESS || first_port == 0 ||
      second_port == 0 || first_port == second_port ||
      socket_bind_udp("", first_port, &other, &other_port) != Status::RESOURCE_IN_USE ||
      other != 0 || other_port != 0) {
    return false;
  }

  struct PeerSocket {
    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    ~PeerSocket() {
      if (fd >= 0) ::close(fd);
    }
    bool send_to(uint16_t port, char value) const {
      sockaddr_in address{};
      address.sin_family = AF_INET;
      address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      address.sin_port = htons(port);
      return ::sendto(fd, &value, 1, 0, reinterpret_cast<sockaddr*>(&address), sizeof(address)) ==
             1;
    }
  } peer;
  if (peer.fd < 0 || !peer.send_to(first_port, 'a')) {
    return false;
  }
  auto held = receive_burst(first);
  if (!contains_byte(held, first, 'a') || !send_byte(first, 'b')) {
    return false;
  }
  pollfd poll_peer{peer.fd, POLLIN, 0};
  char reply = 0;
  if (::poll(&poll_peer, 1, 2000) != 1 || ::recv(peer.fd, &reply, 1, MSG_DONTWAIT) != 1 ||
      reply != 'b') {
    return false;
  }

  if (!peer.send_to(first_port, 'c') ||
      !wait_until([&] { return SocketEngineQueueTestPeer::runtime_udp_queue_full(first); }) ||
      socket_close(first) != Status::SUCCESS || !contains_byte(held, first, 'a') ||
      socket_close(first) != Status::INVALID_PARAMETER ||
      socket_bind_udp("", first_port, &other, &other_port) != Status::SUCCESS ||
      other_port != first_port || other == first || send_byte(first, 'x') ||
      !peer.send_to(second_port, 'd') || !peer.send_to(other_port, 'e')) {
    return false;
  }

  return contains_byte(receive_burst(second), second, 'd') &&
         contains_byte(receive_burst(other), other, 'e') &&
         socket_close(second) == Status::SUCCESS && socket_close(other) == Status::SUCCESS;
}

bool runtime_udp_connect() {
  if (daqiri_init_from_yaml_string(deferred_config("udp")) != Status::SUCCESS) {
    return false;
  }
  const ShutdownOnExit cleanup;
  uintptr_t receiver = 0, connected = 0, unrelated = 0;
  uint16_t receiver_port = 0, connected_port = 0, unrelated_port = 0;
  if (socket_connect_udp("127.0.0.1", 0, "", 0, &connected, &connected_port) !=
          Status::INVALID_PARAMETER ||
      connected != 0 || connected_port != 0 ||
      socket_bind_udp("", 0, &receiver, &receiver_port) != Status::SUCCESS ||
      socket_connect_udp("127.0.0.1", receiver_port, "", 0, &connected, &connected_port) !=
          Status::SUCCESS ||
      socket_connect_udp("127.0.0.1", connected_port, "", 0, &unrelated, &unrelated_port) !=
          Status::SUCCESS) {
    return false;
  }

  // The connected socket can send before receiving, and Linux filters other peers.
  return send_byte(connected, 'a') && contains_byte(receive_burst(receiver), receiver, 'a') &&
         send_byte(unrelated, 'x') && send_byte(receiver, 'b') &&
         contains_byte(receive_burst(connected), connected, 'b') &&
         socket_close(unrelated) == Status::SUCCESS && socket_close(connected) == Status::SUCCESS &&
         socket_close(receiver) == Status::SUCCESS;
}

bool runtime_tcp_lifecycle() {
  if (daqiri_init_from_yaml_string(deferred_config("tcp")) != Status::SUCCESS) {
    return false;
  }
  const ShutdownOnExit cleanup;
  uintptr_t listener = 0, client = 0, accepted = 0, replacement = 0, source_probe = 0;
  uint16_t listen_port = 0, source_port = 0, replacement_port = 0, requested_source_port = 0;
  if (socket_listen_tcp("", 0, &listener, &listen_port) != Status::SUCCESS ||
      socket_accept_tcp(listener, &accepted) != Status::NOT_READY ||
      socket_listen_tcp("", listen_port, &replacement, &replacement_port) !=
          Status::RESOURCE_IN_USE ||
      socket_listen_tcp("", 0, &source_probe, &requested_source_port) != Status::SUCCESS ||
      socket_close(source_probe) != Status::SUCCESS ||
      socket_connect_tcp("127.0.0.1", listen_port, "", requested_source_port, &client,
                         &source_port) != Status::SUCCESS ||
      listen_port == 0 || source_port == 0 || source_port != requested_source_port ||
      !wait_until([&] { return socket_accept_tcp(listener, &accepted) == Status::SUCCESS; }) ||
      accepted == client || accepted == listener || socket_close(listener) != Status::SUCCESS ||
      socket_accept_tcp(listener, &replacement) != Status::INVALID_PARAMETER) {
    return false;
  }

  if (!send_byte(client, 'a') || !contains_byte(receive_burst(accepted), accepted, 'a') ||
      !send_byte(accepted, 'b') || !contains_byte(receive_burst(client), client, 'b') ||
      socket_listen_tcp("", listen_port, &replacement, &replacement_port) != Status::SUCCESS ||
      replacement == listener || replacement_port != listen_port ||
      socket_close(client) != Status::SUCCESS || socket_close(accepted) != Status::SUCCESS ||
      socket_close(replacement) != Status::SUCCESS) {
    return false;
  }
  return socket_connect_tcp("127.0.0.1", listen_port, "", 0, &client, &source_port) ==
             Status::CONNECT_FAILURE &&
         client == 0 && source_port == 0;
}

bool runtime_tcp_receive_eof() {
  if (daqiri_init_from_yaml_string(deferred_config("tcp")) != Status::SUCCESS) {
    return false;
  }
  const ShutdownOnExit cleanup;
  uintptr_t listener = 0, client = 0, accepted = 0;
  uint16_t listen_port = 0, client_port = 0;
  BurstParams* burst = nullptr;
  if (socket_listen_tcp("", 0, &listener, &listen_port) != Status::SUCCESS ||
      socket_connect_tcp("127.0.0.1", listen_port, "", 0, &client, &client_port) !=
          Status::SUCCESS ||
      !wait_until([&] { return socket_accept_tcp(listener, &accepted) == Status::SUCCESS; }) ||
      get_rx_burst(&burst, accepted, false) != Status::NULL_PTR || burst != nullptr ||
      !send_byte(client, 'a') || !SocketEngineQueueTestPeer::finish_runtime_tcp_send(client) ||
      !wait_until([&] {
        return SocketEngineQueueTestPeer::runtime_tcp_has_queued_data_at_eof(accepted);
      })) {
    return false;
  }

  // The profile queue has no receive backlog for this runtime connection.
  uint16_t profile_port = 0, profile_queue = 0;
  if (socket_get_port_queue(accepted, &profile_port, &profile_queue) != Status::SUCCESS ||
      get_rx_burst(&burst, profile_port, profile_queue) != Status::NULL_PTR || burst != nullptr ||
      !contains_byte(receive_burst(accepted), accepted, 'a')) {
    return false;
  }

  return get_rx_burst(&burst, accepted, false) == Status::END_OF_STREAM && burst == nullptr &&
         get_rx_burst(&burst, accepted, false) == Status::END_OF_STREAM && burst == nullptr &&
         send_byte(accepted, 'b') && contains_byte(receive_burst(client), client, 'b') &&
         socket_close(accepted) == Status::SUCCESS && socket_close(client) == Status::SUCCESS &&
         socket_close(listener) == Status::SUCCESS;
}

}  // namespace

int main() {
  if (!daqiri::SocketEngineQueueTestPeer::roce_tx_timestamps()) {
    std::cerr << "RoCE socket engine did not delegate TX timestamps to RDMA\n";
    return 1;
  }
  {
    daqiri::SocketEngine engine;
    daqiri::BurstParams burst{};
    daqiri::TxTimestampId id = 123;
    uint64_t timestamp_ns = 123;
    if (engine.request_packet_tx_timestamp(&burst, 0, &id) != daqiri::Status::NOT_SUPPORTED ||
        id != daqiri::INVALID_TX_TIMESTAMP_ID ||
        engine.get_packet_tx_timestamp(123, &timestamp_ns) != daqiri::Status::NOT_SUPPORTED ||
        timestamp_ns != 0 || engine.release_tx_timestamp(123) != daqiri::Status::NOT_SUPPORTED) {
      std::cerr << "unsupported engine returned a TX timestamp\n";
      return 1;
    }
  }
  cpu_set_t allowed;
  CPU_ZERO(&allowed);
  if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0) {
    return 1;
  }
  int allowed_core = -1;
  for (int core = 0; core < CPU_SETSIZE; ++core) {
    if (CPU_ISSET(core, &allowed)) {
      allowed_core = core;
      break;
    }
  }
  if (allowed_core < 0 ||
      !daqiri::SocketEngineQueueTestPeer::tcp_registration_checks_affinity(allowed_core, true) ||
      !daqiri::SocketEngineQueueTestPeer::tcp_registration_checks_affinity(-1, true) ||
      !daqiri::SocketEngineQueueTestPeer::tcp_registration_checks_affinity(CPU_SETSIZE, false)) {
    std::cerr << "TCP registration did not propagate RX affinity startup results\n";
    return 1;
  }
  if (!daqiri::SocketEngineQueueTestPeer::tcp_device_receive_error_is_connection_local()) {
    std::cerr << "A TCP device RX error must stay local to the failing connection\n";
    return 1;
  }
  if (!daqiri::SocketEngineQueueTestPeer::idle_connection_does_not_reserve_capacity()) {
    std::cerr << "idle TCP connection blocked an active peer\n";
    return 1;
  }
  if (!daqiri::SocketEngineQueueTestPeer::bounded_queue_blocks_until_pop()) {
    std::cerr << "bounded TCP RX queue did not unblock after a pop\n";
    return 1;
  }
  if (!daqiri::SocketEngineQueueTestPeer::shutdown_wakes_blocked_receiver()) {
    std::cerr << "blocked TCP RX queue did not wake for shutdown\n";
    return 1;
  }
  if (!daqiri::SocketEngineQueueTestPeer::udp_queue_is_bounded_by_packet_capacity()) {
    std::cerr << "UDP RX queue exceeded its packet capacity\n";
    return 1;
  }
  if (!runtime_udp_lifecycle()) {
    std::cerr << "Runtime UDP bind, traffic, close, or rebind failed\n";
    return 1;
  }
  if (!runtime_udp_connect()) {
    std::cerr << "Runtime UDP connect or peer filtering failed\n";
    return 1;
  }
  if (!runtime_tcp_lifecycle()) {
    std::cerr << "Runtime TCP bind, accept, traffic, or listener close failed\n";
    return 1;
  }
  if (!runtime_tcp_receive_eof()) {
    std::cerr << "Runtime TCP EOF did not follow queued data or preserve replies\n";
    return 1;
  }
  return 0;
}
