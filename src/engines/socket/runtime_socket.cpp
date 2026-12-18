/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "daqiri_socket_engine.h"
#include "tcp_devmem_tx.h"

#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <functional>
#include <limits>

namespace daqiri {
namespace {

constexpr uintptr_t kRuntimeSocketBit = uintptr_t{1}
                                        << (std::numeric_limits<uintptr_t>::digits - 1);
std::atomic<uintptr_t> next_runtime_socket_id{1};

}  // namespace

SocketEngine::RuntimeSocket::~RuntimeSocket() {
  if (fd >= 0) {
    ::close(fd);
  }
  if (wake_fd >= 0) {
    ::close(wake_fd);
  }
}

bool SocketEngine::is_runtime_socket_id(uintptr_t id) {
  return (id & kRuntimeSocketBit) != 0;
}

std::shared_ptr<SocketEngine::RuntimeSocket> SocketEngine::find_runtime_socket(uintptr_t id) {
  std::lock_guard<std::mutex> lock(runtime_mutex_);
  const auto it = runtime_sockets_.find(id);
  return it == runtime_sockets_.end() ? nullptr : it->second;
}

const SocketEngine::EndpointState* SocketEngine::deferred_socket_profile() const {
  for (const auto& endpoint : endpoints_) {
    if (endpoint && endpoint->socket_cfg.mode_ == SocketMode::DEFERRED) {
      return endpoint.get();
    }
  }
  return nullptr;
}

Status SocketEngine::socket_bind_udp(const std::string& local_addr, uint16_t local_port,
                                     uintptr_t* conn_id, uint16_t* bound_port) {
  if (cfg_.common_.protocol != SocketProtocol::UDP) {
    return Status::NOT_SUPPORTED;
  }
  return open_runtime_socket(local_addr, local_port, nullptr, conn_id, bound_port);
}

Status SocketEngine::socket_connect_udp(const std::string& remote_addr, uint16_t remote_port,
                                        const std::string& local_addr, uint16_t local_port,
                                        uintptr_t* conn_id, uint16_t* bound_port) {
  return connect_runtime_socket(SocketProtocol::UDP, remote_addr, remote_port, local_addr,
                                local_port, conn_id, bound_port);
}

Status SocketEngine::socket_listen_tcp(const std::string& local_addr, uint16_t local_port,
                                       uintptr_t* listener_id, uint16_t* bound_port) {
  if (cfg_.common_.protocol != SocketProtocol::TCP) {
    return Status::NOT_SUPPORTED;
  }
  return open_runtime_socket(local_addr, local_port, nullptr, listener_id, bound_port);
}

Status SocketEngine::socket_connect_tcp(const std::string& remote_addr, uint16_t remote_port,
                                        const std::string& local_addr, uint16_t local_port,
                                        uintptr_t* conn_id, uint16_t* bound_port) {
  return connect_runtime_socket(SocketProtocol::TCP, remote_addr, remote_port, local_addr,
                                local_port, conn_id, bound_port);
}

Status SocketEngine::connect_runtime_socket(SocketProtocol protocol, const std::string& remote_addr,
                                            uint16_t remote_port, const std::string& local_addr,
                                            uint16_t local_port, uintptr_t* conn_id,
                                            uint16_t* bound_port) {
  if (cfg_.common_.protocol != protocol) {
    return Status::NOT_SUPPORTED;
  }
  sockaddr_in remote{};
  if (remote_port == 0 || !parse_ipv4_addr(remote_addr, remote_port, &remote)) {
    return Status::INVALID_PARAMETER;
  }
  return open_runtime_socket(local_addr, local_port, &remote, conn_id, bound_port);
}

Status SocketEngine::open_runtime_socket(const std::string& local_addr, uint16_t local_port,
                                         const sockaddr_in* remote, uintptr_t* id,
                                         uint16_t* bound_port) {
  if (!id || !bound_port) {
    return Status::INVALID_PARAMETER;
  }
  if (!running_.load()) {
    return Status::NOT_READY;
  }
  const auto* profile = deferred_socket_profile();
  if (!profile) {
    return Status::NOT_SUPPORTED;
  }

  const auto& address = local_addr.empty() ? profile->socket_cfg.local_ip_ : local_addr;
  sockaddr_in local{};
  if (!parse_ipv4_addr(address, local_port, &local)) {
    return Status::INVALID_PARAMETER;
  }

  const bool udp = cfg_.common_.protocol == SocketProtocol::UDP;
  const auto& config = profile->socket_cfg;
  sockaddr_in configured_peer{};
  if (udp && !remote && (!config.remote_ip_.empty() || config.remote_port_ != 0)) {
    if (config.remote_port_ == 0 ||
        !parse_ipv4_addr(config.remote_ip_, config.remote_port_, &configured_peer)) {
      return Status::INVALID_PARAMETER;
    }
    remote = &configured_peer;
  }

  auto socket = std::make_shared<RuntimeSocket>();
  socket->listener = !udp && !remote;
  const int type = udp ? SOCK_DGRAM : SOCK_STREAM;
  socket->fd = ::socket(AF_INET, type | SOCK_CLOEXEC | (socket->listener ? SOCK_NONBLOCK : 0), 0);
  if (socket->fd < 0) {
    DAQIRI_LOG_ERROR("Could not create runtime socket: {}", strerror(errno));
    return Status::GENERIC_FAILURE;
  }
  if (!udp && !apply_socket_int_option(socket->fd, SOL_SOCKET, SO_REUSEADDR, 1,
                                       "runtime TCP socket", true)) {
    return Status::GENERIC_FAILURE;
  }
  try {
    bind_tcp_device_socket(*profile, socket->fd);
  } catch (const std::exception& error) {
    DAQIRI_LOG_ERROR("Runtime TCP device socket: {}", error.what());
    return Status::GENERIC_FAILURE;
  }
  if (::bind(socket->fd, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0) {
    const int error = errno;
    DAQIRI_LOG_ERROR("Runtime socket bind failed for {}:{}: {}", address, local_port,
                     strerror(error));
    return error == EADDRINUSE ? Status::RESOURCE_IN_USE : Status::GENERIC_FAILURE;
  }
  if (socket->listener && ::listen(socket->fd, SOMAXCONN) != 0) {
    const int error = errno;
    DAQIRI_LOG_ERROR("Runtime TCP listen failed: {}", strerror(error));
    return error == EADDRINUSE ? Status::RESOURCE_IN_USE : Status::GENERIC_FAILURE;
  }
  if (remote &&
      ::connect(socket->fd, reinterpret_cast<const sockaddr*>(remote), sizeof(*remote)) != 0) {
    DAQIRI_LOG_ERROR("Runtime {} connect failed: {}", udp ? "UDP" : "TCP", strerror(errno));
    return Status::CONNECT_FAILURE;
  }
  socklen_t size = sizeof(local);
  if (::getsockname(socket->fd, reinterpret_cast<sockaddr*>(&local), &size) != 0) {
    DAQIRI_LOG_ERROR("Runtime socket getsockname failed: {}", strerror(errno));
    return Status::GENERIC_FAILURE;
  }
  const auto status = start_runtime_socket(socket, id, udp && remote != nullptr);
  if (status == Status::SUCCESS) {
    *bound_port = ntohs(local.sin_port);
  }
  return status;
}

Status SocketEngine::socket_accept_tcp(uintptr_t listener_id, uintptr_t* conn_id) {
  if (cfg_.common_.protocol != SocketProtocol::TCP) {
    return Status::NOT_SUPPORTED;
  }
  if (!conn_id) {
    return Status::INVALID_PARAMETER;
  }
  const auto listener = find_runtime_socket(listener_id);
  if (!listener || !listener->listener) {
    return Status::INVALID_PARAMETER;
  }

  auto socket = std::make_shared<RuntimeSocket>();
  {
    std::lock_guard<std::mutex> lock(listener->io_mutex);
    if (!listener->open.load()) {
      return Status::INVALID_PARAMETER;
    }
    socket->fd = ::accept4(listener->fd, nullptr, nullptr, SOCK_CLOEXEC);
    if (socket->fd < 0) {
      if (errno == EAGAIN || errno == EINTR) {
        return Status::NOT_READY;
      }
      DAQIRI_LOG_ERROR("Runtime TCP accept failed: {}", strerror(errno));
      return Status::GENERIC_FAILURE;
    }
  }
  return start_runtime_socket(socket, conn_id);
}

Status SocketEngine::start_runtime_socket(const std::shared_ptr<RuntimeSocket>& socket,
                                          uintptr_t* id, bool udp_connected) {
  const auto* profile = deferred_socket_profile();
  const auto conn_id = next_runtime_socket_id.fetch_add(1) | kRuntimeSocketBit;
  try {
    if (!socket->listener) {
      auto queue = std::make_shared<RxQueueState>();
      queue->port = profile->port;
      queue->queue = profile->rx_queue;
      queue->max_packets = profile->rx_queue_state->max_packets;
      if (cfg_.common_.protocol == SocketProtocol::UDP) {
        socket->udp = std::make_unique<EndpointState>();
        auto& endpoint = *socket->udp;
        endpoint.socket_cfg.mode_ = udp_connected ? SocketMode::CLIENT : SocketMode::SERVER;
        endpoint.port = profile->port;
        endpoint.rx_queue = profile->rx_queue;
        endpoint.rx_cpu_core = profile->rx_cpu_core;
        endpoint.rx_batch_size = udp_connected ? profile->rx_batch_size : 1;
        endpoint.max_packet_size = profile->max_packet_size;
        endpoint.rx_queue_state = std::move(queue);
        endpoint.rx_metrics = profile->rx_metrics;
        endpoint.primary_conn_id = conn_id;
        endpoint.udp_fd = socket->fd;

        socket->wake_fd = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (socket->wake_fd < 0) {
          return Status::GENERIC_FAILURE;
        }
        endpoint.io_thread = std::thread(&SocketEngine::receive_udp, this, std::ref(endpoint),
                                         &socket->open, socket->wake_fd);
        std::unique_lock<std::mutex> lock(endpoint.io_start_mutex);
        endpoint.io_start_cv.wait(lock, [&] { return endpoint.io_start_complete; });
        if (!endpoint.io_start_success) {
          lock.unlock();
          stop_runtime_socket(*socket);
          return Status::GENERIC_FAILURE;
        }
      } else {
        apply_socket_int_option(socket->fd, IPPROTO_TCP, TCP_NODELAY, 1, "runtime TCP socket",
                                false);
        socket->tcp = std::make_shared<ConnectionState>();
        auto& connection = *socket->tcp;
        connection.runtime_managed = true;
        connection.conn_id = conn_id;
        connection.fd = socket->fd;
        connection.port = profile->port;
        connection.queue = profile->rx_queue;
        connection.rx_queue = std::move(queue);
        connection.rx_metrics = profile->rx_metrics;
        if (profile->tcp_device_tx_pool) {
          connection.device_tx =
              std::make_shared<tcp_devmem::TxConnection>(socket->fd, profile->tcp_device_tx_pool);
        }
        connection.running.store(true);
        connection.rx_thread = std::thread(&SocketEngine::tcp_rx_loop, this, socket->tcp);
        std::unique_lock<std::mutex> lock(connection.rx_start_mutex);
        connection.rx_start_cv.wait(lock, [&] { return connection.rx_start_complete; });
        if (!connection.rx_start_success) {
          lock.unlock();
          stop_runtime_socket(*socket);
          return Status::GENERIC_FAILURE;
        }
      }
    }

    {
      std::lock_guard<std::mutex> lock(runtime_mutex_);
      if (running_.load()) {
        runtime_sockets_.emplace(conn_id, socket);
        *id = conn_id;
        return Status::SUCCESS;
      }
    }
    stop_runtime_socket(*socket);
    return Status::NOT_READY;
  } catch (const std::exception& e) {
    DAQIRI_LOG_ERROR("Runtime socket startup failed: {}", e.what());
    stop_runtime_socket(*socket);
    return Status::GENERIC_FAILURE;
  }
}

void SocketEngine::stop_runtime_socket(RuntimeSocket& socket) {
  const auto queue =
      socket.udp ? socket.udp->rx_queue_state : (socket.tcp ? socket.tcp->rx_queue : nullptr);
  socket.open.store(false);
  if (queue) {
    {
      std::lock_guard<std::mutex> lock(queue->mutex);
      if (socket.tcp) {
        socket.tcp->running.store(false);
      }
    }
    queue->capacity_cv.notify_all();
  }
  if (socket.wake_fd >= 0) {
    int result;
    do {
      result = ::eventfd_write(socket.wake_fd, 1);
    } while (result < 0 && errno == EINTR);
  }
  if (socket.tcp) {
    ::shutdown(socket.fd, SHUT_RDWR);
  }
  if (socket.udp && socket.udp->io_thread.joinable()) {
    socket.udp->io_thread.join();
  }
  if (socket.tcp && socket.tcp->rx_thread.joinable()) {
    socket.tcp->rx_thread.join();
  }
  if (socket.wake_fd >= 0) {
    ::close(socket.wake_fd);
    socket.wake_fd = -1;
  }
  {
    std::lock_guard<std::mutex> lock(socket.io_mutex);
    if (socket.fd >= 0) {
      ::close(socket.fd);
      socket.fd = -1;
    }
    if (socket.tcp && socket.tcp->device_tx) {
      socket.tcp->device_tx->close();
    }
  }
  if (queue) {
    clear_rx_queue(*queue);
  }
}

Status SocketEngine::socket_close(uintptr_t socket_id) {
  if (is_roce_protocol()) {
    return Status::NOT_SUPPORTED;
  }
  std::shared_ptr<RuntimeSocket> socket;
  {
    std::lock_guard<std::mutex> lock(runtime_mutex_);
    const auto it = runtime_sockets_.find(socket_id);
    if (it == runtime_sockets_.end()) {
      return Status::INVALID_PARAMETER;
    }
    socket = std::move(it->second);
    runtime_sockets_.erase(it);
  }
  stop_runtime_socket(*socket);
  return Status::SUCCESS;
}

void SocketEngine::close_runtime_sockets() {
  decltype(runtime_sockets_) sockets;
  {
    std::lock_guard<std::mutex> lock(runtime_mutex_);
    sockets.swap(runtime_sockets_);
  }
  for (const auto& entry : sockets) {
    stop_runtime_socket(*entry.second);
  }
}

Status SocketEngine::send_runtime_burst(uintptr_t id, BurstParams* burst) {
  const auto socket = find_runtime_socket(id);
  Status status = Status::INVALID_PARAMETER;
  if (socket && !socket->listener) {
    std::lock_guard<std::mutex> lock(socket->io_mutex);
    if (socket->open.load()) {
      size_t sent_pkts = 0;
      uint64_t sent_bytes = 0;
      const bool sent =
          socket->udp ? send_udp_burst(*socket->udp, burst, &sent_pkts, &sent_bytes, MSG_DONTWAIT)
                      : send_tcp_burst(*socket->tcp, burst, &sent_pkts, &sent_bytes);
      const auto& counters = deferred_socket_profile()->tx_metrics;
      tx_pkts_.fetch_add(sent_pkts);
      tx_bytes_.fetch_add(sent_bytes);
      metrics::add_tx(counters, sent_pkts, sent_bytes);
      if (!sent) {
        metrics::add_dropped(counters, "send_failure", burst->hdr.hdr.num_pkts - sent_pkts);
      }
      status = sent ? Status::SUCCESS : Status::CONNECT_FAILURE;
    }
  }
  free_all_packets(burst);
  free_tx_burst(burst);
  return status;
}

}  // namespace daqiri
