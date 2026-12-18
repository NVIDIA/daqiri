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

#include "daqiri_socket_engine.h"
#include "tcp_devmem_pool.h"
#include "tcp_devmem_rx.h"

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <system_error>

namespace daqiri {
namespace {

using tcp_devmem::Batch;
using tcp_devmem::DmabufCmsg;
using tcp_devmem::DmabufToken;
using tcp_devmem::kBatch;

constexpr uint32_t kSocketDeviceRx = 1U << 31;
constexpr size_t kReadBytes = 256 * 1024;

// Kernel tokens are tied to the receiving socket. Retain the socket and
// DMA-BUF binding until the application returns its last burst, even after FIN
// or an explicit runtime socket_close().
struct DeviceReceiver {
  DeviceReceiver(int socket, const std::shared_ptr<tcp_devmem::Pool>& storage)
      : pool(storage), fd(fcntl(socket, F_DUPFD_CLOEXEC, 0)) {
    if (fd < 0) {
      throw std::system_error(errno, std::generic_category(), "retain TCP device RX socket");
    }
  }
  ~DeviceReceiver() { close(fd); }
  DeviceReceiver(const DeviceReceiver&) = delete;
  DeviceReceiver& operator=(const DeviceReceiver&) = delete;

  const std::shared_ptr<tcp_devmem::Pool> pool;
  const int fd;
};

struct DeviceTokens {
  explicit DeviceTokens(const std::shared_ptr<DeviceReceiver>& socket) : receiver(socket) {}
  ~DeviceTokens() { release(0, count); }
  DeviceTokens(const DeviceTokens&) = delete;
  DeviceTokens& operator=(const DeviceTokens&) = delete;

  void release(size_t first, size_t size) {
    std::array<DmabufToken, kBatch> returns;
    size_t pending = 0;
    for (size_t i = first; i < first + size; ++i) {
      if (tokens[i].count != 0) {
        returns[pending++] = tokens[i];
        tokens[i].count = 0;
      }
    }
    if (pending > 0) {
      const int result = setsockopt(receiver->fd, SOL_SOCKET, tcp_devmem::kSoDevmemDontneed,
                                    returns.data(), pending * sizeof(DmabufToken));
      if (result != static_cast<int>(pending)) {
        DAQIRI_LOG_ERROR("TCP device RX token release returned {} for {} tokens", result, pending);
        ::shutdown(receiver->fd, SHUT_RDWR);
      }
    }
  }

  std::shared_ptr<DeviceReceiver> receiver;
  std::array<DmabufToken, kBatch> tokens{};
  size_t count = 0;
};

}  // namespace

bool SocketEngine::free_device_packets(BurstParams* burst, size_t first, size_t count) {
  if (!(burst->hdr.hdr.burst_flags & kSocketDeviceRx)) {
    return false;
  }
  auto& owner = *static_cast<DeviceTokens*>(burst->custom_pkt_data.get());
  owner.release(first, count);
  for (size_t i = first; i < first + count; ++i) {
    burst->pkts[0][i] = nullptr;
  }
  return true;
}

void SocketEngine::tcp_device_rx_loop(ConnectionState& conn, const EndpointState& endpoint,
                                       bool pinned) {
  std::shared_ptr<DeviceReceiver> receiver;
  if (pinned) {
    try {
      receiver = std::make_shared<DeviceReceiver>(conn.fd.load(), endpoint.tcp_device_pool);
    } catch (const std::exception& error) {
      DAQIRI_LOG_ERROR("TCP device RX startup: {}", error.what());
    }
  }
  {
    std::lock_guard<std::mutex> lock(conn.rx_start_mutex);
    conn.rx_start_success = receiver != nullptr;
    conn.rx_start_complete = true;
  }
  conn.rx_start_cv.notify_one();

  bool received_fin = false;
  size_t reserved = 0;
  if (receiver) {
    try {
      std::array<uint8_t, kReadBytes> scratch;
      alignas(cmsghdr) std::array<uint8_t, kBatch * CMSG_SPACE(sizeof(DmabufCmsg))> control;

      while (running_.load() && conn.running.load()) {
        // MSG_PEEK could allocate kernel DMA-BUF tokens for data that has not
        // been consumed. Poll before reserving queue space instead.
        pollfd pfd{receiver->fd, POLLIN, 0};
        if (poll(&pfd, 1, -1) < 0) {
          if (errno == EINTR) {
            continue;
          }
          throw std::system_error(errno, std::generic_category(), "poll TCP device RX");
        }
        reserved = reserve_rx_packets(conn.rx_queue, kBatch, &conn.running);
        if (!reserved) {
          break;
        }

        auto tokens = std::make_shared<DeviceTokens>(receiver);
        iovec iov{scratch.data(), scratch.size()};
        msghdr msg{};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = control.data();
        msg.msg_controllen = reserved * CMSG_SPACE(sizeof(DmabufCmsg));
        const ssize_t received = recvmsg(receiver->fd, &msg,
                                         tcp_devmem::kMsgSockDevmem | MSG_DONTWAIT);
        if (received == 0) {
          received_fin = true;
          break;
        }
        if (received < 0) {
          if (errno == EINTR || errno == EAGAIN) {
            cancel_rx_packet_reservation(conn.rx_queue, reserved);
            reserved = 0;
            continue;
          }
          throw std::system_error(errno, std::generic_category(), "recvmsg(MSG_SOCK_DEVMEM)");
        }

        const Batch batch = tcp_devmem::parse_batch(msg, received, receiver->pool->id(),
                                                   receiver->pool->size(), 0);
        tokens->tokens = batch.tokens;
        tokens->count = batch.count;
        if (batch.invalid || batch.host_bytes || batch.count == 0 || batch.count > reserved) {
          throw std::runtime_error(
              "TCP device RX received invalid or host-backed payload. Check NIC flow steering "
              "to the DMA-BUF RX queue");
        }
        receiver->pool->flush_writes();

        auto burst = std::make_unique<BurstParams>();
        auto pointers = std::make_unique<void*[]>(batch.count);
        auto lengths = std::make_unique<uint32_t[]>(batch.count);
        for (size_t i = 0; i < batch.count; ++i) {
          pointers[i] = receiver->pool->data() + batch.fragments[i].device_offset;
          lengths[i] = batch.fragments[i].size;
        }
        set_header(burst.get(), conn.port, conn.queue, batch.count, 1);
        set_connection_id(burst.get(), conn.conn_id);
        burst->hdr.hdr.burst_flags = kSocketDeviceRx;
        burst->hdr.hdr.nbytes = batch.device_bytes;
        burst->pkts[0] = pointers.get();
        burst->pkt_lens[0] = lengths.get();
        burst->custom_pkt_data = std::move(tokens);
        push_rx_burst(conn.rx_queue, burst.get(), reserved);
        (void)burst.release();
        (void)pointers.release();
        (void)lengths.release();
        reserved = 0;
        rx_pkts_.fetch_add(batch.count);
        rx_bytes_.fetch_add(batch.device_bytes);
        metrics::add_rx(conn.rx_metrics, batch.count, batch.device_bytes);
      }
    } catch (const std::exception& error) {
      if (running_.load() && conn.running.load()) {
        DAQIRI_LOG_ERROR("TCP device RX connection {}: {}", conn.conn_id, error.what());
        std::lock_guard<std::mutex> lock(conn.rx_queue->mutex);
        conn.rx_queue->device_rx_failed = true;
      }
      ::shutdown(receiver->fd, SHUT_RDWR);
    }
  }

  cancel_rx_packet_reservation(conn.rx_queue, reserved);
  if (received_fin && conn.runtime_managed) {
    std::lock_guard<std::mutex> lock(conn.rx_queue->mutex);
    conn.rx_queue->end_of_stream = running_.load() && conn.running.load();
  }
  conn.running.store(false);
  if (!conn.runtime_managed) {
    close_tcp_connection(conn);
  }
}

}  // namespace daqiri
