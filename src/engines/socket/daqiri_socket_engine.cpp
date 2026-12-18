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

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "daqiri_socket_engine.h"
#include "tcp_devmem_pool.h"
#include "tcp_devmem_tx.h"

#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>
#include <vector>

#include <daqiri/logging.hpp>

#if DAQIRI_ENGINE_RDMA
#include "src/engines/rdma/daqiri_rdma_engine.h"
#endif

namespace daqiri {

namespace {

constexpr size_t kMaxUdpPayloadBytes = 65507;
constexpr uint32_t kMaxUdpRxBatch = 32;

std::string sockaddr_to_ip(const sockaddr_in& addr) {
  char ip_buf[INET_ADDRSTRLEN] = {0};
  if (inet_ntop(AF_INET, &addr.sin_addr, ip_buf, sizeof(ip_buf)) == nullptr) {
    return "";
  }
  return std::string(ip_buf);
}

bool pin_socket_rx_thread(int cpu_core, uint16_t port, const char* transport) {
  if (cpu_core < 0) {
    return true;
  }
  if (cpu_core >= CPU_SETSIZE) {
    DAQIRI_LOG_ERROR("{} RX I/O thread for port {} requested invalid CPU {}", transport, port,
                     cpu_core);
    return false;
  }

  cpu_set_t cpuset;
  CPU_ZERO(&cpuset);
  CPU_SET(cpu_core, &cpuset);
  const int status = pthread_setaffinity_np(pthread_self(), sizeof(cpuset), &cpuset);
  if (status != 0) {
    DAQIRI_LOG_ERROR("Failed to pin {} RX I/O thread for port {} to CPU {}: {}", transport, port,
                     cpu_core, strerror(status));
    return false;
  }

  DAQIRI_LOG_INFO("{} RX I/O thread for port {} pinned to CPU {}", transport, port, cpu_core);
  return true;
}

}  // namespace

bool SocketEngine::parse_ipv4_addr(const std::string& ip, uint16_t port, sockaddr_in* addr) {
  *addr = {};
  addr->sin_family = AF_INET;
  addr->sin_port = htons(port);
  if (::inet_pton(AF_INET, ip.c_str(), &addr->sin_addr) == 1) {
    return true;
  }
  DAQIRI_LOG_ERROR("Invalid IPv4 address '{}'", ip);
  return false;
}

SocketEngine::SocketEngine() = default;

SocketEngine::~SocketEngine() {
  shutdown();
}

bool SocketEngine::is_roce_protocol() const {
  return cfg_.common_.stream_type == StreamType::SOCKET &&
         cfg_.common_.protocol == SocketProtocol::ROCE;
}

Status SocketEngine::roce_not_initialized(const char* op_name) const {
  DAQIRI_LOG_ERROR("{} is only supported with roce:// endpoints and an initialized RDMA engine",
                   op_name);
  return Status::NOT_SUPPORTED;
}

bool SocketEngine::apply_socket_int_option(int fd,
                                           int level,
                                           int name,
                                           int value,
                                           const char* context,
                                           bool required) const {
  if (::setsockopt(fd, level, name, &value, sizeof(value)) == 0) { return true; }

  if (required) {
    DAQIRI_LOG_ERROR("{} setsockopt(level={}, name={}) failed: {}",
                     context,
                     level,
                     name,
                     strerror(errno));
  } else {
    DAQIRI_LOG_WARN("{} default setsockopt(level={}, name={}) failed: {}",
                    context,
                    level,
                    name,
                    strerror(errno));
  }
  return !required;
}

bool SocketEngine::set_config_and_initialize(const NetworkConfig& cfg) {
  cfg_ = cfg;

  if (!Engine::validate_config() || !detail::validate_socket_memory(cfg_)) {
    DAQIRI_LOG_CRITICAL("Config validation failed");
    return false;
  }

  for (size_t i = 0; i < cfg_.ifs_.size(); ++i) {
    cfg_.ifs_[i].port_id_ = static_cast<uint16_t>(i);
  }

  if (is_roce_protocol()) {
#if DAQIRI_ENGINE_RDMA
    roce_engine_ = std::make_unique<RdmaEngine>();
    initialized_ = roce_engine_->set_config_and_initialize(cfg_);
    return initialized_;
#else
    DAQIRI_LOG_ERROR(
        "Socket engine built without RDMA support; roce:// endpoints are unavailable");
    initialized_ = false;
    return false;
#endif
  }

  initialize();
  return initialized_;
}

void SocketEngine::initialize() {
  if (is_roce_protocol()) {
#if DAQIRI_ENGINE_RDMA
    if (roce_engine_ != nullptr && !roce_engine_->is_initialized()) {
      roce_engine_->initialize();
      initialized_ = roce_engine_->is_initialized();
      return;
    }
    initialized_ = roce_engine_ != nullptr;
#else
    initialized_ = false;
#endif
    return;
  }

  running_.store(true);
  initialized_ = false;

  try {
    endpoints_.clear();
    default_connection_by_port_.clear();
    server_connections_.clear();
    endpoints_.reserve(cfg_.ifs_.size());

    for (size_t i = 0; i < cfg_.ifs_.size(); ++i) {
      const auto& if_cfg = cfg_.ifs_[i];
      auto ep = std::make_unique<EndpointState>();
      ep->if_index = static_cast<int>(i);
      ep->port = cfg_.ifs_[i].port_id_;
      ep->address = if_cfg.address_;
      ep->socket_cfg = if_cfg.socket_;
      ep->rx_queue = select_queue_id(if_cfg.rx_.queues_);
      ep->tx_queue = select_queue_id(if_cfg.tx_.queues_);
      if (ep->socket_cfg.mode_ == SocketMode::DEFERRED && if_cfg.rx_.queues_.empty()) {
        ep->rx_queue = ep->tx_queue;
      }
      ep->rx_cpu_core = select_cpu_core(if_cfg.rx_.queues_);
      if (cfg_.common_.protocol == SocketProtocol::UDP) {
        ep->rx_batch_size = select_batch_size(if_cfg.rx_.queues_);
        if (ep->socket_cfg.mode_ == SocketMode::SERVER && ep->socket_cfg.remote_ip_.empty() &&
            ep->rx_batch_size > 1) {
          DAQIRI_LOG_WARN(
              "UDP server '{}' has no configured remote_addr; limiting RX batch_size to 1",
              if_cfg.name_);
          ep->rx_batch_size = 1;
        }
      }
      ep->tx_batch_size = select_batch_size(if_cfg.tx_.queues_);
      ep->max_packet_size = static_cast<size_t>(std::max(1, select_max_packet_size(if_cfg)));
      ep->rx_queue_state = get_or_create_rx_queue(ep->port, ep->rx_queue);
      ep->rx_queue_state->max_packets = select_rx_queue_capacity(if_cfg);
      if (cfg_.common_.protocol == SocketProtocol::TCP && !if_cfg.rx_.queues_.empty()) {
        const auto& regions = if_cfg.rx_.queues_.front().common_.mrs_;
        if (!regions.empty()) {
          const auto mr = cfg_.mrs_.find(regions.front());
          if (mr != cfg_.mrs_.end() && mr->second.kind_ == MemoryKind::DEVICE) {
            ep->tcp_device_pool = tcp_devmem::Pool::create(ep->address, ep->rx_queue, mr->second);
            DAQIRI_LOG_INFO("TCP device RX bound {} queue {} to a {}-byte GPU {} pool", ep->address,
                            ep->rx_queue, ep->tcp_device_pool->size(), mr->second.affinity_);
          }
        }
      }
      if (cfg_.common_.protocol == SocketProtocol::TCP && !if_cfg.tx_.queues_.empty()) {
        const auto& regions = if_cfg.tx_.queues_.front().common_.mrs_;
        if (!regions.empty()) {
          const auto mr = cfg_.mrs_.find(regions.front());
          if (mr != cfg_.mrs_.end() && mr->second.kind_ == MemoryKind::DEVICE) {
            ep->tcp_device_tx_pool = std::make_shared<tcp_devmem::TxPool>(ep->address, mr->second);
            DAQIRI_LOG_INFO(
                "TCP device TX bound {} to a GPU {} DMA-BUF with {} buffers of {} bytes",
                ep->address, mr->second.affinity_, mr->second.num_bufs_, mr->second.buf_size_);
          }
        }
      }
      if (cfg_.common_.protocol == SocketProtocol::TCP ||
          cfg_.common_.protocol == SocketProtocol::UDP) {
        DAQIRI_LOG_INFO("{} RX queue port={} queue={} capacity={} packets",
                        socket_protocol_to_string(cfg_.common_.protocol), ep->port, ep->rx_queue,
                        ep->rx_queue_state->max_packets);
      }
      ep->rx_metrics = metrics::get_or_create_queue("socket",
                                                     if_cfg.name_.empty() ? if_cfg.address_
                                                                          : if_cfg.name_,
                                                     ep->port,
                                                     std::to_string(ep->rx_queue));
      ep->tx_metrics = metrics::get_or_create_queue("socket",
                                                     if_cfg.name_.empty() ? if_cfg.address_
                                                                          : if_cfg.name_,
                                                     ep->port,
                                                     std::to_string(ep->tx_queue));
      endpoints_.push_back(std::move(ep));
    }

    for (auto& ep : endpoints_) {
      if (ep->socket_cfg.mode_ == SocketMode::DEFERRED) {
        continue;
      }
      if (cfg_.common_.protocol == SocketProtocol::TCP) {
        setup_tcp_endpoint(*ep);
      } else if (cfg_.common_.protocol == SocketProtocol::UDP) {
        setup_udp_endpoint(*ep);
      } else {
        DAQIRI_LOG_ERROR("Unsupported socket protocol '{}'", socket_protocol_to_string(cfg_.common_.protocol));
        shutdown();
        return;
      }
    }

    initialized_ = true;
    DAQIRI_LOG_INFO("Socket engine initialized for protocol '{}'", socket_protocol_to_string(cfg_.common_.protocol));
  } catch (const std::exception& e) {
    DAQIRI_LOG_ERROR("Socket engine initialization failed: {}", e.what());
    shutdown();
  }
}

void SocketEngine::run() {
  if (is_roce_protocol()) {
#if DAQIRI_ENGINE_RDMA
    if (roce_engine_ != nullptr) { roce_engine_->run(); }
#endif
    return;
  }
}

void* SocketEngine::get_packet_ptr(BurstParams* burst, int idx) {
  return get_segment_packet_ptr(burst, 0, idx);
}

uint32_t SocketEngine::get_packet_length(BurstParams* burst, int idx) {
  return get_segment_packet_length(burst, 0, idx);
}

void* SocketEngine::get_segment_packet_ptr(BurstParams* burst, int seg, int idx) {
  if (burst == nullptr || seg < 0 || seg >= MAX_NUM_SEGS || burst->pkts[seg] == nullptr || idx < 0 ||
      idx >= static_cast<int>(burst->hdr.hdr.num_pkts)) {
    return nullptr;
  }
  return burst->pkts[seg][idx];
}

uint32_t SocketEngine::get_segment_packet_length(BurstParams* burst, int seg, int idx) {
  if (burst == nullptr || seg < 0 || seg >= MAX_NUM_SEGS || burst->pkt_lens[seg] == nullptr || idx < 0 ||
      idx >= static_cast<int>(burst->hdr.hdr.num_pkts)) {
    return 0;
  }
  return burst->pkt_lens[seg][idx];
}

FlowId SocketEngine::get_packet_flow_id(BurstParams* burst, int idx) {
  return 0;
}

Status SocketEngine::get_packet_rx_timestamp(BurstParams* burst, int idx, uint64_t* timestamp_ns) {
  if (is_roce_protocol()) {
#if DAQIRI_ENGINE_RDMA
    return roce_engine_ != nullptr ? roce_engine_->get_packet_rx_timestamp(burst, idx, timestamp_ns)
                                   : roce_not_initialized("get_packet_rx_timestamp");
#else
    return roce_not_initialized("get_packet_rx_timestamp");
#endif
  }
  (void)burst;
  (void)idx;
  (void)timestamp_ns;
  return Status::NOT_SUPPORTED;
}

Status SocketEngine::request_packet_tx_timestamp(BurstParams* burst, int idx, TxTimestampId* id) {
  if (!id) return Status::NULL_PTR;
  *id = INVALID_TX_TIMESTAMP_ID;
  if (!burst) return Status::NULL_PTR;
  if (is_roce_protocol()) {
#if DAQIRI_ENGINE_RDMA
    return roce_engine_ ? roce_engine_->request_packet_tx_timestamp(burst, idx, id)
                        : roce_not_initialized("request_packet_tx_timestamp");
#else
    return roce_not_initialized("request_packet_tx_timestamp");
#endif
  }
  return Status::NOT_SUPPORTED;
}

Status SocketEngine::get_packet_tx_timestamp(TxTimestampId id, uint64_t* timestamp_ns) {
  if (!timestamp_ns) return Status::NULL_PTR;
  *timestamp_ns = 0;
  if (is_roce_protocol()) {
#if DAQIRI_ENGINE_RDMA
    return roce_engine_ ? roce_engine_->get_packet_tx_timestamp(id, timestamp_ns)
                        : roce_not_initialized("get_packet_tx_timestamp");
#else
    return roce_not_initialized("get_packet_tx_timestamp");
#endif
  }
  return Status::NOT_SUPPORTED;
}

Status SocketEngine::release_tx_timestamp(TxTimestampId id) {
  if (is_roce_protocol()) {
#if DAQIRI_ENGINE_RDMA
    return roce_engine_ ? roce_engine_->release_tx_timestamp(id)
                        : roce_not_initialized("release_tx_timestamp");
#else
    return roce_not_initialized("release_tx_timestamp");
#endif
  }
  return Status::NOT_SUPPORTED;
}

void* SocketEngine::get_packet_extra_info(BurstParams* burst, int idx) {
  return nullptr;
}

Status SocketEngine::get_tx_packet_burst(BurstParams* burst) {
  if (is_roce_protocol()) {
#if DAQIRI_ENGINE_RDMA
    return roce_engine_ != nullptr ? roce_engine_->get_tx_packet_burst(burst) : roce_not_initialized("get_tx_packet_burst");
#else
    return roce_not_initialized("get_tx_packet_burst");
#endif
  }

  if (burst == nullptr) { return Status::INVALID_PARAMETER; }

  const auto conn_id = get_connection_id(burst);
  const bool runtime = is_runtime_socket_id(conn_id);
  const auto* ep = endpoint_for_port(burst->hdr.hdr.port_id);
  if (runtime) {
    const auto socket = find_runtime_socket(conn_id);
    if (!socket || socket->listener || !socket->open.load()) {
      return Status::INVALID_PARAMETER;
    }
    ep = deferred_socket_profile();
    burst->hdr.hdr.port_id = ep->port;
    burst->hdr.hdr.q_id = ep->tx_queue;
  }
  const auto num_pkts = burst->hdr.hdr.num_pkts > 0 ? burst->hdr.hdr.num_pkts : (ep ? ep->tx_batch_size : 1);
  const auto pkt_size = ep ? ep->max_packet_size : static_cast<size_t>(65536);

  if (num_pkts == 0) {
    DAQIRI_LOG_ERROR("TX burst requested with zero packets");
    return Status::INVALID_PARAMETER;
  }

  if (ep && ep->tcp_device_tx_pool) {
    if (burst->hdr.hdr.q_id != ep->tx_queue || burst->pkts[0] != nullptr) {
      return Status::INVALID_PARAMETER;
    }
    auto buffers = std::make_shared<tcp_devmem::TxBuffers>(ep->tcp_device_tx_pool);
    if (!buffers->acquire(num_pkts)) {
      return Status::NO_FREE_PACKET_BUFFERS;
    }
    auto packets = std::make_unique<void*[]>(num_pkts);
    auto lengths = std::make_unique<uint32_t[]>(num_pkts);
    for (size_t i = 0; i < num_pkts; ++i) {
      packets[i] = buffers->data(i);
    }
    burst->hdr.hdr.num_pkts = num_pkts;
    burst->hdr.hdr.num_segs = 1;
    burst->hdr.hdr.burst_flags |= tcp_devmem::kDeviceTxBurst;
    burst->pkts[0] = packets.release();
    burst->pkt_lens[0] = lengths.release();
    burst->custom_pkt_data = std::move(buffers);
    return Status::SUCCESS;
  }

  burst->hdr.hdr.num_pkts = num_pkts;
  burst->hdr.hdr.num_segs = 1;

  burst->pkts[0] = new void*[num_pkts]();
  burst->pkt_lens[0] = new uint32_t[num_pkts]();

  for (size_t i = 0; i < num_pkts; ++i) {
    burst->pkts[0][i] = static_cast<void*>(new uint8_t[pkt_size]);
    burst->pkt_lens[0][i] = 0;
  }

  return Status::SUCCESS;
}

Status SocketEngine::set_eth_header(BurstParams* burst, int idx, char* dst_addr) {
  if (is_roce_protocol()) {
#if DAQIRI_ENGINE_RDMA
    return roce_engine_ != nullptr ? roce_engine_->set_eth_header(burst, idx, dst_addr)
                                : roce_not_initialized("set_eth_header");
#else
    return roce_not_initialized("set_eth_header");
#endif
  }

  DAQIRI_LOG_ERROR(
      "set_eth_header is not supported for stream_type=socket with protocol={}; "
      "kernel sockets own L2/L3/L4 headers",
      socket_protocol_to_string(cfg_.common_.protocol));
  return Status::NOT_SUPPORTED;
}

Status SocketEngine::set_ipv4_header(BurstParams* burst, int idx, int ip_len, uint8_t proto,
                                  unsigned int src_host, unsigned int dst_host) {
  if (is_roce_protocol()) {
#if DAQIRI_ENGINE_RDMA
    return roce_engine_ != nullptr ? roce_engine_->set_ipv4_header(burst, idx, ip_len, proto, src_host, dst_host)
                                : roce_not_initialized("set_ipv4_header");
#else
    return roce_not_initialized("set_ipv4_header");
#endif
  }

  DAQIRI_LOG_ERROR(
      "set_ipv4_header is not supported for stream_type=socket with protocol={}; "
      "kernel sockets own L2/L3/L4 headers",
      socket_protocol_to_string(cfg_.common_.protocol));
  return Status::NOT_SUPPORTED;
}

Status SocketEngine::set_udp_header(BurstParams* burst, int idx, int udp_len, uint16_t src_port,
                                 uint16_t dst_port) {
  if (is_roce_protocol()) {
#if DAQIRI_ENGINE_RDMA
    return roce_engine_ != nullptr ? roce_engine_->set_udp_header(burst, idx, udp_len, src_port, dst_port)
                                : roce_not_initialized("set_udp_header");
#else
    return roce_not_initialized("set_udp_header");
#endif
  }

  DAQIRI_LOG_ERROR(
      "set_udp_header is not supported for stream_type=socket with protocol={}; "
      "kernel sockets own L2/L3/L4 headers",
      socket_protocol_to_string(cfg_.common_.protocol));
  return Status::NOT_SUPPORTED;
}

Status SocketEngine::set_udp_payload(BurstParams* burst, int idx, void* data, int len) {
  if (burst == nullptr || burst->pkts[0] == nullptr || idx < 0 ||
      idx >= static_cast<int>(burst->hdr.hdr.num_pkts) || data == nullptr || len < 0) {
    return Status::INVALID_PARAMETER;
  }

  if (const auto* buffers = tcp_devmem::tx_buffers(burst)) {
    if (static_cast<size_t>(idx) >= buffers->count() || !buffers->data(idx) ||
        static_cast<size_t>(len) > buffers->buffer_size()) {
      return Status::INVALID_PARAMETER;
    }
    try {
      buffers->copy(idx, data, len);
    } catch (const std::exception& error) {
      DAQIRI_LOG_ERROR("TCP device TX: {}", error.what());
      return Status::GENERIC_FAILURE;
    }
    return Status::SUCCESS;
  }

  std::memcpy(burst->pkts[0][idx], data, static_cast<size_t>(len));
  return Status::SUCCESS;
}

bool SocketEngine::is_tx_burst_available(BurstParams* burst) {
  if (is_roce_protocol()) {
#if DAQIRI_ENGINE_RDMA
    return roce_engine_ != nullptr && roce_engine_->is_tx_burst_available(burst);
#else
    return false;
#endif
  }

  if (burst != nullptr) {
    const auto* ep = endpoint_for_port(burst->hdr.hdr.port_id);
    if (is_runtime_socket_id(get_connection_id(burst))) {
      const auto socket = find_runtime_socket(get_connection_id(burst));
      if (!socket || socket->listener || !socket->open.load()) {
        return false;
      }
      ep = deferred_socket_profile();
    }
    if (ep && ep->tcp_device_tx_pool) {
      const auto count = burst->hdr.hdr.num_pkts > 0 ? burst->hdr.hdr.num_pkts : ep->tx_batch_size;
      return ep->tcp_device_tx_pool->available(count);
    }
  }
  return true;
}

Status SocketEngine::set_packet_lengths(BurstParams* burst, int idx,
                                     const std::initializer_list<int>& lens) {
  if (is_roce_protocol()) {
#if DAQIRI_ENGINE_RDMA
    return roce_engine_ != nullptr ? roce_engine_->set_packet_lengths(burst, idx, lens)
                                : roce_not_initialized("set_packet_lengths");
#else
    return roce_not_initialized("set_packet_lengths");
#endif
  }

  if (burst == nullptr || burst->pkt_lens[0] == nullptr || idx < 0 ||
      idx >= static_cast<int>(burst->hdr.hdr.num_pkts) || lens.size() == 0) {
    return Status::INVALID_PARAMETER;
  }

  const int length = *lens.begin();
  if (const auto* buffers = tcp_devmem::tx_buffers(burst)) {
    if (lens.size() != 1 || length < 0 || static_cast<size_t>(idx) >= buffers->count() ||
        static_cast<size_t>(length) > buffers->buffer_size()) {
      return Status::INVALID_PARAMETER;
    }
  }
  burst->pkt_lens[0][idx] = static_cast<uint32_t>(length);
  return Status::SUCCESS;
}

void SocketEngine::free_all_segment_packets(BurstParams* burst, int seg) {
  if (burst == nullptr || seg < 0 || seg >= MAX_NUM_SEGS || burst->pkts[seg] == nullptr) { return; }
  if (seg == 0 && free_device_packets(burst, 0, burst->hdr.hdr.num_pkts)) {
    return;
  }
  if (auto* buffers = seg == 0 ? tcp_devmem::tx_buffers(burst) : nullptr) {
    buffers->release(0, buffers->count());
    std::fill_n(burst->pkts[0], buffers->count(), nullptr);
    return;
  }
  for (size_t i = 0; i < burst->hdr.hdr.num_pkts; ++i) {
    auto* pkt = reinterpret_cast<uint8_t*>(burst->pkts[seg][i]);
    delete[] pkt;
    burst->pkts[seg][i] = nullptr;
  }
}

void SocketEngine::free_all_packets(BurstParams* burst) {
  if (burst == nullptr) { return; }
  const int num_segs = std::clamp(burst->hdr.hdr.num_segs, 0, MAX_NUM_SEGS);
  for (int seg = 0; seg < num_segs; ++seg) {
    free_all_segment_packets(burst, seg);
  }
}

void SocketEngine::free_packet_segment(BurstParams* burst, int seg, int pkt) {
  if (burst == nullptr || seg < 0 || seg >= MAX_NUM_SEGS || burst->pkts[seg] == nullptr || pkt < 0 ||
      pkt >= static_cast<int>(burst->hdr.hdr.num_pkts)) {
    return;
  }
  if (seg == 0 && free_device_packets(burst, pkt, 1)) {
    return;
  }
  if (auto* buffers = seg == 0 ? tcp_devmem::tx_buffers(burst) : nullptr) {
    if (static_cast<size_t>(pkt) < buffers->count()) {
      buffers->release(pkt, 1);
      burst->pkts[0][pkt] = nullptr;
    }
    return;
  }
  auto* data = reinterpret_cast<uint8_t*>(burst->pkts[seg][pkt]);
  delete[] data;
  burst->pkts[seg][pkt] = nullptr;
}

void SocketEngine::free_packet(BurstParams* burst, int pkt) {
  free_packet_segment(burst, 0, pkt);
}

void SocketEngine::free_packet_arrays(BurstParams* burst) {
  if (burst == nullptr) { return; }
  for (int seg = 0; seg < MAX_NUM_SEGS; ++seg) {
    delete[] burst->pkts[seg];
    burst->pkts[seg] = nullptr;
    delete[] burst->pkt_lens[seg];
    burst->pkt_lens[seg] = nullptr;
  }
}

void SocketEngine::free_rx_burst(BurstParams* burst) {
  if (is_roce_protocol()) {
#if DAQIRI_ENGINE_RDMA
    if (roce_engine_ != nullptr) {
      roce_engine_->free_rx_burst(burst);
      return;
    }
#endif
    return;
  }

  free_packet_arrays(burst);
  delete burst;
}

void SocketEngine::free_tx_burst(BurstParams* burst) {
  if (is_roce_protocol()) {
#if DAQIRI_ENGINE_RDMA
    if (roce_engine_ != nullptr) {
      roce_engine_->free_tx_burst(burst);
      return;
    }
#endif
    return;
  }

  free_packet_arrays(burst);
  delete burst;
}

Status SocketEngine::set_packet_tx_time(BurstParams* burst, int idx, uint64_t time) {
#if DAQIRI_ENGINE_RDMA
  if (is_roce_protocol()) {
    return roce_engine_ != nullptr ? roce_engine_->set_packet_tx_time(burst, idx, time)
                                   : roce_not_initialized("set_packet_tx_time");
  }
#endif
  return Status::NOT_SUPPORTED;
}

void SocketEngine::close_fd(int& fd) {
  if (fd >= 0) {
    ::shutdown(fd, SHUT_RDWR);
    ::close(fd);
    fd = -1;
  }
}

void SocketEngine::close_fd(std::atomic<int>& fd) {
  int owned_fd = fd.exchange(-1);
  close_fd(owned_fd);
}

void SocketEngine::close_tcp_connection(ConnectionState& conn) {
  close_fd(conn.fd);
  if (conn.device_tx) {
    conn.device_tx->close();
  }
}

void SocketEngine::close_all_connections() {
  std::vector<std::shared_ptr<ConnectionState>> conn_copy;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    for (auto& kv : connections_) {
      conn_copy.push_back(kv.second);
    }
    connections_.clear();
    default_connection_by_port_.clear();
    server_connections_.clear();
  }

  for (auto& conn : conn_copy) {
    if (conn == nullptr) { continue; }
    if (conn->rx_queue != nullptr) {
      {
        std::lock_guard<std::mutex> lock(conn->rx_queue->mutex);
        conn->running.store(false);
      }
      conn->rx_queue->capacity_cv.notify_all();
    } else {
      conn->running.store(false);
    }
    close_tcp_connection(*conn);
  }

  for (auto& conn : conn_copy) {
    if (conn != nullptr && conn->rx_thread.joinable()) {
      conn->rx_thread.join();
    }
  }
}

void SocketEngine::clear_rx_queues() {
  for (auto& ep : endpoints_) {
    if (ep == nullptr || ep->rx_queue_state == nullptr) { continue; }
    clear_rx_queue(*ep->rx_queue_state);
  }
}

void SocketEngine::clear_rx_queue(RxQueueState& queue) {
  std::lock_guard<std::mutex> lock(queue.mutex);
  while (!queue.bursts.empty()) {
    auto* burst = queue.bursts.front();
    queue.bursts.pop();
    if (burst != nullptr) {
      free_all_packets(burst);
      free_rx_burst(burst);
    }
  }
  queue.queued_packets = 0;
  queue.reserved_packets = 0;
}

void SocketEngine::shutdown() {
  // Idempotency guard: shutdown() may be invoked a second time via
  // ~SocketEngine during C++ __cxa_finalize, after the spdlog default logger
  // has been destroyed. Any DAQIRI_LOG_INFO from the cascade (here, the
  // RoCE branch, or the engine method this delegates to) would then crash
  // inside spdlog::sink_it_. Skip the whole body on subsequent calls.
  //
  // The guard checks BOTH flags because initialize() sets initialized_=false
  // and running_=true before running setup, then sets initialized_=true on
  // success. If setup throws, the catch block calls shutdown() with
  // initialized_=false and running_=true to clean up any threads/sockets
  // that were spawned partway. Guarding on initialized_ alone would skip
  // that cleanup. Both flags are only cleared together after a successful
  // shutdown() body, so the post-shutdown re-entry from __cxa_finalize is
  // the only case where the guard fires.
  if (!initialized_ && !running_.load()) { return; }
  if (is_roce_protocol()) {
#if DAQIRI_ENGINE_RDMA
    if (roce_engine_ != nullptr) {
      roce_engine_->shutdown();
      initialized_ = false;
    }
#endif
    return;
  }

  running_.store(false);
  close_runtime_sockets();

  for (auto& ep : endpoints_) {
    if (ep == nullptr) { continue; }
    ep->accept_running.store(false);
    close_fd(ep->listen_fd);
  }

  close_all_connections();

  for (auto& ep : endpoints_) {
    if (ep == nullptr) { continue; }
    if (ep->accept_thread.joinable()) { ep->accept_thread.join(); }
    if (ep->io_thread.joinable()) { ep->io_thread.join(); }
  }

  clear_rx_queues();
  endpoints_.clear();
  initialized_ = false;
}

void SocketEngine::print_stats() {
  if (is_roce_protocol()) {
#if DAQIRI_ENGINE_RDMA
    if (roce_engine_ != nullptr) {
      roce_engine_->print_stats();
      return;
    }
#endif
  }

  DAQIRI_LOG_INFO("Socket engine stats: tx_pkts={} tx_bytes={} rx_pkts={} rx_bytes={}",
                  tx_pkts_.load(),
                  tx_bytes_.load(),
                  rx_pkts_.load(),
                  rx_bytes_.load());
}

uint64_t SocketEngine::get_burst_tot_byte(BurstParams* burst) {
  if (burst == nullptr || burst->pkt_lens[0] == nullptr) { return 0; }
  uint64_t total = 0;
  for (size_t i = 0; i < burst->hdr.hdr.num_pkts; ++i) {
    total += burst->pkt_lens[0][i];
  }
  return total;
}

BurstParams* SocketEngine::create_tx_burst_params() {
  return new BurstParams{};
}

Status SocketEngine::pop_rx_burst(const std::shared_ptr<RxQueueState>& qstate, BurstParams** burst,
                                  const ConnectionState* conn) {
  if (burst == nullptr || qstate == nullptr) { return Status::INVALID_PARAMETER; }

  std::unique_lock<std::mutex> lock(qstate->mutex);
  if (qstate->bursts.empty()) {
    *burst = nullptr;
    if (conn != nullptr && conn->device_rx_failed) {
      return Status::GENERIC_FAILURE;
    }
    return qstate->end_of_stream ? Status::END_OF_STREAM : Status::NULL_PTR;
  }

  *burst = qstate->bursts.front();
  qstate->bursts.pop();
  qstate->queued_packets -= (*burst)->hdr.hdr.num_pkts;
  lock.unlock();
  qstate->capacity_cv.notify_one();
  return Status::SUCCESS;
}

size_t SocketEngine::reserve_rx_packets(const std::shared_ptr<RxQueueState>& qstate,
                                        size_t requested_packets,
                                        const std::atomic<bool>* connection_running) {
  if (qstate == nullptr || requested_packets == 0) {
    return 0;
  }

  std::unique_lock<std::mutex> lock(qstate->mutex);
  qstate->capacity_cv.wait(lock, [&] {
    if (!running_.load() || (connection_running != nullptr && !connection_running->load())) {
      return true;
    }
    return qstate->queued_packets + qstate->reserved_packets < qstate->max_packets;
  });
  if (!running_.load() || (connection_running != nullptr && !connection_running->load())) {
    return 0;
  }

  const size_t available = qstate->max_packets - qstate->queued_packets - qstate->reserved_packets;
  const size_t reserved = std::min(requested_packets, available);
  qstate->reserved_packets += reserved;
  return reserved;
}

void SocketEngine::cancel_rx_packet_reservation(const std::shared_ptr<RxQueueState>& qstate,
                                                size_t reserved_packets) {
  if (qstate == nullptr || reserved_packets == 0) {
    return;
  }

  {
    std::lock_guard<std::mutex> lock(qstate->mutex);
    qstate->reserved_packets -= reserved_packets;
  }
  qstate->capacity_cv.notify_one();
}

void SocketEngine::push_rx_burst(const std::shared_ptr<RxQueueState>& qstate, BurstParams* burst,
                                 size_t reserved_packets) {
  if (burst == nullptr) {
    cancel_rx_packet_reservation(qstate, reserved_packets);
    return;
  }
  if (qstate == nullptr) {
    DAQIRI_LOG_ERROR("Socket RX burst has no destination queue; releasing it");
    free_all_packets(burst);
    free_rx_burst(burst);
    return;
  }
  std::lock_guard<std::mutex> lock(qstate->mutex);
  qstate->bursts.push(burst);
  qstate->reserved_packets -= reserved_packets;
  qstate->queued_packets += burst->hdr.hdr.num_pkts;
}

Status SocketEngine::get_rx_burst(BurstParams** burst, int port, int q) {
  if (is_roce_protocol()) {
#if DAQIRI_ENGINE_RDMA
    return roce_engine_ != nullptr ? roce_engine_->get_rx_burst(burst, port, q)
                                : roce_not_initialized("get_rx_burst");
#else
    return roce_not_initialized("get_rx_burst");
#endif
  }

  for (auto& ep : endpoints_) {
    if (ep != nullptr && ep->port == static_cast<uint16_t>(port) && ep->rx_queue == static_cast<uint16_t>(q)) {
      return pop_rx_burst(ep->rx_queue_state, burst);
    }
  }

  if (burst != nullptr) { *burst = nullptr; }
  return Status::INVALID_PARAMETER;
}

Status SocketEngine::get_rx_burst(BurstParams** burst, uintptr_t conn_id, bool server) {
  if (is_roce_protocol()) {
#if DAQIRI_ENGINE_RDMA
    return roce_engine_ != nullptr ? roce_engine_->get_rx_burst(burst, conn_id, server)
                                : roce_not_initialized("get_rx_burst");
#else
    return roce_not_initialized("get_rx_burst");
#endif
  }

  if (is_runtime_socket_id(conn_id)) {
    if (burst == nullptr) {
      return Status::INVALID_PARAMETER;
    }
    *burst = nullptr;
    const auto socket = find_runtime_socket(conn_id);
    if (!socket || socket->listener || !socket->open.load()) {
      return Status::INVALID_PARAMETER;
    }
    if (socket->udp) {
      return pop_rx_burst(socket->udp->rx_queue_state, burst);
    }
    return pop_rx_burst(socket->tcp->rx_queue, burst, socket->tcp.get());
  }

  std::shared_ptr<ConnectionState> conn;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    auto it = connections_.find(conn_id);
    if (it == connections_.end()) {
      if (burst != nullptr) { *burst = nullptr; }
      return Status::INVALID_PARAMETER;
    }
    conn = it->second;
  }

  return pop_rx_burst(conn->rx_queue, burst, conn.get());
}

void SocketEngine::free_rx_metadata(BurstParams* burst) {
  if (is_roce_protocol()) {
#if DAQIRI_ENGINE_RDMA
    if (roce_engine_ != nullptr) {
      roce_engine_->free_rx_metadata(burst);
      return;
    }
#endif
    return;
  }

  free_packet_arrays(burst);
  delete burst;
}

void SocketEngine::free_tx_metadata(BurstParams* burst) {
  if (is_roce_protocol()) {
#if DAQIRI_ENGINE_RDMA
    if (roce_engine_ != nullptr) {
      roce_engine_->free_tx_metadata(burst);
      return;
    }
#endif
    return;
  }

  free_packet_arrays(burst);
  delete burst;
}

SocketEngine::EndpointState* SocketEngine::endpoint_for_port(uint16_t port) {
  for (auto& ep : endpoints_) {
    if (ep != nullptr && ep->port == port) { return ep.get(); }
  }
  return nullptr;
}

const SocketEngine::EndpointState* SocketEngine::endpoint_for_port(uint16_t port) const {
  for (const auto& ep : endpoints_) {
    if (ep != nullptr && ep->port == port) { return ep.get(); }
  }
  return nullptr;
}

bool SocketEngine::send_tcp_burst(const ConnectionState& conn, BurstParams* burst,
                                  size_t* sent_pkts, uint64_t* sent_bytes) {
  if (sent_pkts != nullptr) { *sent_pkts = 0; }
  if (sent_bytes != nullptr) { *sent_bytes = 0; }
  if (burst == nullptr || burst->pkts[0] == nullptr || burst->pkt_lens[0] == nullptr) { return false; }

  const size_t num_pkts = burst->hdr.hdr.num_pkts;
  if (num_pkts == 0) { return true; }

  auto* device = conn.device_tx.get();
  const auto* buffers = tcp_devmem::tx_buffers(burst);
  if (device ? (!buffers || !device->owns(*buffers) || num_pkts > buffers->count())
             : buffers != nullptr) {
    DAQIRI_LOG_ERROR("TCP TX burst does not match the connection's memory region");
    return false;
  }

  std::vector<iovec> iovs;
  iovs.reserve(num_pkts);
  size_t zero_len_pkts = 0;
  for (size_t i = 0; i < num_pkts; ++i) {
    const auto len = static_cast<size_t>(burst->pkt_lens[0][i]);
    if (len == 0) {
      ++zero_len_pkts;
      continue;
    }
    iovec iov{};
    if (buffers) {
      const auto* data = buffers->data(i);
      if (!data || data != burst->pkts[0][i] || len > buffers->buffer_size()) {
        DAQIRI_LOG_ERROR("Invalid TCP device TX buffer or length at index {}", i);
        return false;
      }
      iov.iov_base = reinterpret_cast<void*>(buffers->offset(i));
    } else {
      iov.iov_base = burst->pkts[0][i];
    }
    iov.iov_len = len;
    iovs.push_back(iov);
  }
  if (sent_pkts != nullptr) { *sent_pkts += zero_len_pkts; }
  if (iovs.empty()) { return true; }

  size_t iov_idx = 0;
  size_t iov_off = 0;
  constexpr size_t kMaxIovPerWrite = 1024;
  std::vector<iovec> batch(std::min(kMaxIovPerWrite, iovs.size()));
  std::unique_lock<std::mutex> device_lock;
  uint32_t first_cookie = 0;
  if (device) {
    device_lock = std::unique_lock(device->mutex);
    if (!device->valid()) {
      return false;
    }
    first_cookie = device->next_cookie();
  }

  bool submitted = true;
  while (iov_idx < iovs.size()) {
    const size_t batch_n = std::min(kMaxIovPerWrite, iovs.size() - iov_idx);
    std::copy_n(iovs.begin() + iov_idx, batch_n, batch.begin());
    if (iov_off > 0) {
      if (device) {
        batch[0].iov_base =
            reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(batch[0].iov_base) + iov_off);
      } else {
        batch[0].iov_base = static_cast<uint8_t*>(batch[0].iov_base) + iov_off;
      }
      batch[0].iov_len -= iov_off;
    }

    msghdr message{};
    message.msg_iov = batch.data();
    message.msg_iovlen = batch_n;
    const ssize_t sent =
        device ? device->send(message) : ::sendmsg(conn.fd, &message, MSG_NOSIGNAL);
    if (sent < 0) {
      if (errno == EINTR) { continue; }
      DAQIRI_LOG_ERROR("TCP sendmsg failed: {}", strerror(errno));
      submitted = false;
      break;
    }
    if (sent == 0) {
      DAQIRI_LOG_ERROR("TCP sendmsg returned zero without progress");
      submitted = false;
      break;
    }

    size_t remaining = static_cast<size_t>(sent);
    if (sent_bytes != nullptr) { *sent_bytes += remaining; }

    while (remaining > 0 && iov_idx < iovs.size()) {
      const size_t cur_remaining = iovs[iov_idx].iov_len - iov_off;
      if (remaining < cur_remaining) {
        iov_off += remaining;
        remaining = 0;
      } else {
        remaining -= cur_remaining;
        iov_off = 0;
        ++iov_idx;
        if (sent_pkts != nullptr) { ++(*sent_pkts); }
      }
    }
  }

  return device ? device->finish(first_cookie, submitted) : submitted;
}

bool SocketEngine::send_udp_burst(EndpointState& ep, BurstParams* burst, size_t* sent_pkts,
                                  uint64_t* sent_bytes, int flags) {
  if (sent_pkts != nullptr) { *sent_pkts = 0; }
  if (sent_bytes != nullptr) { *sent_bytes = 0; }
  if (burst == nullptr || burst->pkts[0] == nullptr || burst->pkt_lens[0] == nullptr) { return false; }

  const size_t num_pkts = burst->hdr.hdr.num_pkts;
  if (num_pkts == 0) { return true; }

  bool use_sendto = false;
  sockaddr_in peer{};
  if (ep.socket_cfg.mode_ == SocketMode::SERVER) {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!ep.udp_peer_valid) {
      DAQIRI_LOG_ERROR("UDP server has no learned peer yet; cannot transmit");
      return false;
    }
    peer = ep.udp_peer_addr;
    use_sendto = !ep.udp_peer_configured;
  }

  for (size_t i = 0; i < num_pkts; ++i) {
    const auto len = static_cast<size_t>(burst->pkt_lens[0][i]);
    if (len > kMaxUdpPayloadBytes) {
      DAQIRI_LOG_ERROR("UDP payload length {} exceeds maximum {} bytes", len, kMaxUdpPayloadBytes);
      return false;
    }
  }

  std::vector<mmsghdr> msgs(num_pkts);
  std::vector<iovec> iovs(num_pkts);
  std::vector<sockaddr_in> peers;
  if (use_sendto) { peers.assign(num_pkts, peer); }

  for (size_t i = 0; i < num_pkts; ++i) {
    iovs[i].iov_base = burst->pkts[0][i];
    iovs[i].iov_len = static_cast<size_t>(burst->pkt_lens[0][i]);

    std::memset(&msgs[i], 0, sizeof(mmsghdr));
    msgs[i].msg_hdr.msg_iov = &iovs[i];
    msgs[i].msg_hdr.msg_iovlen = 1;
    if (use_sendto) {
      msgs[i].msg_hdr.msg_name = &peers[i];
      msgs[i].msg_hdr.msg_namelen = sizeof(sockaddr_in);
    }
  }

  size_t offset = 0;
  while (offset < num_pkts) {
    auto* batch = msgs.data() + offset;
    const auto remaining = static_cast<unsigned int>(num_pkts - offset);
    const int sent = ::sendmmsg(ep.udp_fd, batch, remaining, flags);
    if (sent < 0) {
      if (errno == EINTR) { continue; }
      DAQIRI_LOG_ERROR("UDP sendmmsg failed: {}", strerror(errno));
      return false;
    }
    if (sent == 0) {
      DAQIRI_LOG_ERROR("UDP sendmmsg returned zero without progress");
      return false;
    }

    for (int i = 0; i < sent; ++i) {
      if (sent_pkts != nullptr) { ++(*sent_pkts); }
      if (sent_bytes != nullptr) { *sent_bytes += static_cast<uint64_t>(batch[i].msg_len); }
    }

    offset += static_cast<size_t>(sent);
  }

  return true;
}

Status SocketEngine::send_tx_burst(BurstParams* burst) {
  if (is_roce_protocol()) {
#if DAQIRI_ENGINE_RDMA
    return roce_engine_ != nullptr ? roce_engine_->send_tx_burst(burst) : roce_not_initialized("send_tx_burst");
#else
    return roce_not_initialized("send_tx_burst");
#endif
  }

  if (burst == nullptr || burst->pkts[0] == nullptr || burst->pkt_lens[0] == nullptr) {
    return Status::INVALID_PARAMETER;
  }
  const auto conn_id = get_connection_id(burst);
  if (is_runtime_socket_id(conn_id)) {
    return send_runtime_burst(conn_id, burst);
  }

  EndpointState* ep = endpoint_for_port(burst->hdr.hdr.port_id);
  if (ep == nullptr) {
    DAQIRI_LOG_ERROR("No socket endpoint configured for port {}", burst->hdr.hdr.port_id);
    free_all_packets(burst);
    free_tx_burst(burst);
    return Status::INVALID_PARAMETER;
  }

  std::shared_ptr<ConnectionState> conn;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);

    auto requested_id = get_connection_id(burst);
    if (requested_id != 0) {
      auto it = connections_.find(requested_id);
      if (it != connections_.end()) { conn = it->second; }
    }

    if (conn == nullptr) {
      auto dit = default_connection_by_port_.find(ep->port);
      if (dit != default_connection_by_port_.end()) {
        auto cit = connections_.find(dit->second);
        if (cit != connections_.end()) { conn = cit->second; }
      }
    }
  }

  Status status = Status::SUCCESS;
  size_t sent_pkts = 0;
  uint64_t sent_bytes = 0;
  const auto requested_pkts = static_cast<uint64_t>(burst->hdr.hdr.num_pkts);

  if (cfg_.common_.protocol == SocketProtocol::UDP) {
    if (!send_udp_burst(*ep, burst, &sent_pkts, &sent_bytes)) {
      status = Status::CONNECT_FAILURE;
    }
  } else if (cfg_.common_.protocol == SocketProtocol::TCP) {
    if (conn == nullptr || !conn->running.load()) {
      DAQIRI_LOG_ERROR("No active TCP connection for port {}", ep->port);
      status = Status::CONNECT_FAILURE;
    } else {
      if (!send_tcp_burst(*conn, burst, &sent_pkts, &sent_bytes)) {
        status = Status::CONNECT_FAILURE;
      }
    }
  }

  if (sent_pkts > 0) {
    tx_pkts_.fetch_add(sent_pkts);
    metrics::add_tx(ep->tx_metrics, sent_pkts, sent_bytes);
  }
  if (sent_bytes > 0) { tx_bytes_.fetch_add(sent_bytes); }
  if (status != Status::SUCCESS) {
    const uint64_t dropped = requested_pkts > sent_pkts ? requested_pkts - sent_pkts : 1;
    metrics::add_dropped(ep->tx_metrics, "send_failure", dropped);
  }

  free_all_packets(burst);
  free_tx_burst(burst);
  return status;
}

Status SocketEngine::get_mac_addr(int port, char* mac) {
  if (mac == nullptr) { return Status::INVALID_PARAMETER; }
  return Status::NOT_SUPPORTED;
}

bool SocketEngine::validate_config() const {
  if (is_roce_protocol()) {
#if DAQIRI_ENGINE_RDMA
    return roce_engine_ != nullptr ? roce_engine_->validate_config() : false;
#else
    return false;
#endif
  }

  if (cfg_.common_.stream_type != StreamType::SOCKET) {
    DAQIRI_LOG_ERROR("Socket engine requires stream_type=socket");
    return false;
  }

  if (cfg_.common_.protocol != SocketProtocol::TCP && cfg_.common_.protocol != SocketProtocol::UDP) {
    DAQIRI_LOG_ERROR("Socket engine supports tcp/udp directly, or roce via delegation");
    return false;
  }

  return true;
}

std::string SocketEngine::endpoint_key(const std::string& ip, uint16_t port) const {
  return ip + ":" + std::to_string(port);
}

uintptr_t SocketEngine::next_conn_id() {
  return next_conn_id_.fetch_add(1);
}

std::shared_ptr<SocketEngine::RxQueueState> SocketEngine::get_or_create_rx_queue(uint16_t port,
                                                                            uint16_t queue) {
  for (auto& ep : endpoints_) {
    if (ep != nullptr && ep->port == port && ep->rx_queue == queue && ep->rx_queue_state != nullptr) {
      return ep->rx_queue_state;
    }
  }

  auto qstate = std::make_shared<RxQueueState>();
  qstate->port = port;
  qstate->queue = queue;
  return qstate;
}

int SocketEngine::select_max_packet_size(const InterfaceConfig& if_cfg) const {
  int max_size = static_cast<int>(if_cfg.socket_.max_payload_size_);

  auto apply_queue_mr = [&](const auto& queues) {
    for (const auto& queue : queues) {
      for (const auto& mr_name : queue.common_.mrs_) {
        auto mr_it = cfg_.mrs_.find(mr_name);
        if (mr_it == cfg_.mrs_.end()) { continue; }
        max_size = std::max(max_size, static_cast<int>(mr_it->second.buf_size_));
      }
    }
  };

  apply_queue_mr(if_cfg.rx_.queues_);
  apply_queue_mr(if_cfg.tx_.queues_);

  if (max_size <= 0) { max_size = 65536; }
  return max_size;
}

size_t SocketEngine::select_rx_queue_capacity(const InterfaceConfig& if_cfg) const {
  if (if_cfg.rx_.queues_.empty()) { return 1; }

  size_t capacity = std::numeric_limits<size_t>::max();
  for (const auto& mr_name : if_cfg.rx_.queues_.front().common_.mrs_) {
    const auto mr_it = cfg_.mrs_.find(mr_name);
    if (mr_it != cfg_.mrs_.end()) { capacity = std::min(capacity, mr_it->second.num_bufs_); }
  }
  return capacity == std::numeric_limits<size_t>::max() ? 1 : std::max<size_t>(1, capacity);
}

uint16_t SocketEngine::select_queue_id(const std::vector<RxQueueConfig>& queues) const {
  if (queues.empty()) { return 0; }
  return static_cast<uint16_t>(queues.front().common_.id_);
}

uint16_t SocketEngine::select_queue_id(const std::vector<TxQueueConfig>& queues) const {
  if (queues.empty()) { return 0; }
  return static_cast<uint16_t>(queues.front().common_.id_);
}

int SocketEngine::select_cpu_core(const std::vector<RxQueueConfig>& queues) const {
  if (queues.empty() || queues.front().common_.cpu_core_.empty()) {
    return -1;
  }

  const auto& value = queues.front().common_.cpu_core_;
  size_t parsed_chars = 0;
  const int cpu_core = std::stoi(value, &parsed_chars);
  if (parsed_chars != value.size() || cpu_core < -1) {
    throw std::invalid_argument("invalid socket RX queue cpu_core '" + value + "'");
  }
  return cpu_core;
}

uint32_t SocketEngine::select_batch_size(const std::vector<RxQueueConfig>& queues) const {
  if (queues.empty()) {
    return 1;
  }

  const int batch_size = queues.front().common_.batch_size_;
  if (batch_size < 1 || batch_size > static_cast<int>(kMaxUdpRxBatch)) {
    throw std::invalid_argument("socket UDP RX queue batch_size must be between 1 and " +
                                std::to_string(kMaxUdpRxBatch));
  }
  return static_cast<uint32_t>(batch_size);
}

uint32_t SocketEngine::select_batch_size(const std::vector<TxQueueConfig>& queues) const {
  if (queues.empty()) { return 1; }
  return static_cast<uint32_t>(std::max(1, queues.front().common_.batch_size_));
}

std::shared_ptr<SocketEngine::ConnectionState> SocketEngine::register_connection(
    int fd, uint16_t port, uint16_t queue, int if_index, bool server_side, bool is_udp,
    const std::shared_ptr<RxQueueState>& rx_queue, bool start_rx_thread) {
  auto conn = std::make_shared<ConnectionState>();
  conn->conn_id = next_conn_id();
  conn->fd = fd;
  conn->port = port;
  conn->queue = queue;
  conn->if_index = if_index;
  conn->server_side = server_side;
  conn->is_udp = is_udp;
  conn->rx_queue = rx_queue;
  conn->running.store(start_rx_thread);
  if (if_index >= 0 && if_index < static_cast<int>(cfg_.ifs_.size())) {
    const auto& if_cfg = cfg_.ifs_[if_index];
    conn->rx_metrics = metrics::get_or_create_queue("socket",
                                                     if_cfg.name_.empty() ? if_cfg.address_
                                                                          : if_cfg.name_,
                                                     port,
                                                     std::to_string(queue));
    const auto& tx_pool = endpoints_[if_index]->tcp_device_tx_pool;
    if (tx_pool) {
      try {
        conn->device_tx = std::make_shared<tcp_devmem::TxConnection>(fd, tx_pool);
      } catch (const std::exception& error) {
        DAQIRI_LOG_ERROR("TCP device TX setup: {}", error.what());
        close_fd(conn->fd);
        return nullptr;
      }
    }
  }

  // Keep startup private and serialize publication with shutdown's registry
  // snapshot. Until publication, this path alone owns cleanup of the thread.
  std::unique_lock<std::mutex> state_lock(state_mutex_);
  if (!running_.load()) {
    close_fd(conn->fd);
    return nullptr;
  }

  if (start_rx_thread) {
    conn->rx_thread = std::thread(&SocketEngine::tcp_rx_loop, this, conn);
    std::unique_lock<std::mutex> lock(conn->rx_start_mutex);
    conn->rx_start_cv.wait(lock, [&conn] { return conn->rx_start_complete; });
    if (!conn->rx_start_success) {
      lock.unlock();
      conn->rx_thread.join();
      return nullptr;
    }
  }

  connections_[conn->conn_id] = conn;
  return conn;
}

std::shared_ptr<SocketEngine::ConnectionState> SocketEngine::create_tcp_client_connection(
    EndpointState& ep, const std::string& dst_addr, uint16_t dst_port, const std::string& src_addr,
    uint16_t src_port, bool set_as_primary) {
  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    DAQIRI_LOG_ERROR("Failed to create TCP socket: {}", strerror(errno));
    return nullptr;
  }

  apply_socket_int_option(fd, SOL_SOCKET, SO_REUSEADDR, 1, "TCP client socket", false);
  apply_socket_int_option(fd, IPPROTO_TCP, TCP_NODELAY, 1, "TCP client socket", false);
  try {
    bind_tcp_device_socket(ep, fd);
  } catch (const std::exception& error) {
    DAQIRI_LOG_ERROR("TCP device client: {}", error.what());
    close_fd(fd);
    return nullptr;
  }

  if (!src_addr.empty() || src_port != 0) {
    const std::string bind_ip = src_addr.empty() ? std::string("0.0.0.0") : src_addr;
    sockaddr_in bind_addr{};
    if (!parse_ipv4_addr(bind_ip, src_port, &bind_addr)) {
      close_fd(fd);
      return nullptr;
    }

    if (::bind(fd, reinterpret_cast<sockaddr*>(&bind_addr), sizeof(bind_addr)) != 0) {
      DAQIRI_LOG_ERROR("TCP client bind failed for {}:{}: {}", bind_ip, src_port, strerror(errno));
      close_fd(fd);
      return nullptr;
    }
  }

  sockaddr_in dst{};
  if (!parse_ipv4_addr(dst_addr, dst_port, &dst)) {
    close_fd(fd);
    return nullptr;
  }

  const int retry_s = std::max(1, ep.socket_cfg.retry_connect_s_);
  while (running_.load()) {
    if (::connect(fd, reinterpret_cast<sockaddr*>(&dst), sizeof(dst)) == 0) {
      auto conn = register_connection(
          fd, ep.port, ep.rx_queue, ep.if_index, false, false, ep.rx_queue_state, true);
      if (conn == nullptr) {
        return nullptr;
      }
      if (set_as_primary) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        default_connection_by_port_[ep.port] = conn->conn_id;
        ep.primary_conn_id = conn->conn_id;
      }
      DAQIRI_LOG_INFO("Connected TCP client {}:{} on port {}", dst_addr, dst_port, ep.port);
      return conn;
    }

    DAQIRI_LOG_WARN("TCP connect to {}:{} failed: {}. Retrying in {}s",
                    dst_addr,
                    dst_port,
                    strerror(errno),
                    retry_s);
    std::this_thread::sleep_for(std::chrono::seconds(retry_s));
  }

  close_fd(fd);
  return nullptr;
}

void SocketEngine::bind_tcp_device_socket(const EndpointState& ep, int fd) const {
  if (ep.tcp_device_pool) {
    ep.tcp_device_pool->bind_socket(fd);
  } else if (ep.tcp_device_tx_pool) {
    ep.tcp_device_tx_pool->bind_socket(fd);
  }
}

void SocketEngine::setup_tcp_endpoint(EndpointState& ep) {
  if (ep.socket_cfg.mode_ == SocketMode::CLIENT) {
    const auto src_ip = ep.socket_cfg.local_ip_;
    const auto src_port = ep.socket_cfg.local_port_;
    auto conn = create_tcp_client_connection(ep,
                                             ep.socket_cfg.remote_ip_,
                                             ep.socket_cfg.remote_port_,
                                             src_ip,
                                             src_port,
                                             true);
    if (conn == nullptr) {
      throw std::runtime_error("failed to establish configured TCP client connection");
    }
    return;
  }

  int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    throw std::runtime_error("failed to create TCP listen socket");
  }

  apply_socket_int_option(fd, SOL_SOCKET, SO_REUSEADDR, 1, "TCP listen socket", false);
  try {
    bind_tcp_device_socket(ep, fd);
  } catch (...) {
    close_fd(fd);
    throw;
  }

  sockaddr_in bind_addr{};
  if (!parse_ipv4_addr(ep.socket_cfg.local_ip_, ep.socket_cfg.local_port_, &bind_addr)) {
    close_fd(fd);
    throw std::runtime_error("invalid TCP server bind address");
  }

  if (::bind(fd, reinterpret_cast<sockaddr*>(&bind_addr), sizeof(bind_addr)) != 0) {
    const auto err = std::string(strerror(errno));
    close_fd(fd);
    throw std::runtime_error("failed to bind TCP listen socket: " + err);
  }

  if (::listen(fd, 128) != 0) {
    const auto err = std::string(strerror(errno));
    close_fd(fd);
    throw std::runtime_error("failed to listen on TCP socket: " + err);
  }

  ep.listen_fd = fd;
  ep.accept_running.store(true);
  ep.accept_thread = std::thread(&SocketEngine::tcp_accept_loop, this, ep.if_index);

  DAQIRI_LOG_INFO("TCP server listening on {}:{} (port={})",
                  ep.socket_cfg.local_ip_,
                  ep.socket_cfg.local_port_,
                  ep.port);
}

void SocketEngine::setup_udp_endpoint(EndpointState& ep) {
  int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) { throw std::runtime_error("failed to create UDP socket"); }

  apply_socket_int_option(fd, SOL_SOCKET, SO_REUSEADDR, 1, "UDP socket", false);

  if (ep.socket_cfg.mode_ == SocketMode::SERVER) {
    sockaddr_in bind_addr{};
    if (!parse_ipv4_addr(ep.socket_cfg.local_ip_, ep.socket_cfg.local_port_, &bind_addr)) {
      close_fd(fd);
      throw std::runtime_error("invalid UDP server bind address");
    }

    if (::bind(fd, reinterpret_cast<sockaddr*>(&bind_addr), sizeof(bind_addr)) != 0) {
      const auto err = std::string(strerror(errno));
      close_fd(fd);
      throw std::runtime_error("failed to bind UDP server socket: " + err);
    }

    if (!ep.socket_cfg.remote_ip_.empty() || ep.socket_cfg.remote_port_ != 0) {
      sockaddr_in peer_addr{};
      if (ep.socket_cfg.remote_ip_.empty() || ep.socket_cfg.remote_port_ == 0 ||
          !parse_ipv4_addr(ep.socket_cfg.remote_ip_, ep.socket_cfg.remote_port_, &peer_addr)) {
        close_fd(fd);
        throw std::runtime_error("invalid UDP server remote address");
      }
      if (::connect(fd, reinterpret_cast<sockaddr*>(&peer_addr), sizeof(peer_addr)) != 0) {
        const auto err = std::string(strerror(errno));
        close_fd(fd);
        throw std::runtime_error("failed to connect UDP server socket to configured peer: " + err);
      }
      ep.udp_peer_addr = peer_addr;
      ep.udp_peer_valid = true;
      ep.udp_peer_configured = true;
    }
  } else {
    if (!ep.socket_cfg.local_ip_.empty() || ep.socket_cfg.local_port_ != 0) {
      const std::string bind_ip = ep.socket_cfg.local_ip_.empty() ? std::string("0.0.0.0") : ep.socket_cfg.local_ip_;
      sockaddr_in bind_addr{};
      if (!parse_ipv4_addr(bind_ip, ep.socket_cfg.local_port_, &bind_addr)) {
        close_fd(fd);
        throw std::runtime_error("invalid UDP client bind address");
      }
      if (::bind(fd, reinterpret_cast<sockaddr*>(&bind_addr), sizeof(bind_addr)) != 0) {
        const auto err = std::string(strerror(errno));
        close_fd(fd);
        throw std::runtime_error("failed to bind UDP client socket: " + err);
      }
    }

    sockaddr_in dst_addr{};
    if (!parse_ipv4_addr(ep.socket_cfg.remote_ip_, ep.socket_cfg.remote_port_, &dst_addr)) {
      close_fd(fd);
      throw std::runtime_error("invalid UDP client destination address");
    }

    if (::connect(fd, reinterpret_cast<sockaddr*>(&dst_addr), sizeof(dst_addr)) != 0) {
      const auto err = std::string(strerror(errno));
      close_fd(fd);
      throw std::runtime_error("failed to connect UDP client socket: " + err);
    }
  }

  ep.udp_fd = fd;

  auto conn = register_connection(
      fd, ep.port, ep.rx_queue, ep.if_index, ep.socket_cfg.mode_ == SocketMode::SERVER, true,
      ep.rx_queue_state, false);
  ep.primary_conn_id = conn->conn_id;

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    default_connection_by_port_[ep.port] = conn->conn_id;
    if (ep.socket_cfg.mode_ == SocketMode::SERVER) {
      server_connections_[endpoint_key(ep.address, ep.socket_cfg.local_port_)].push_back(conn->conn_id);
      server_connections_[endpoint_key(ep.socket_cfg.local_ip_, ep.socket_cfg.local_port_)].push_back(conn->conn_id);
    }
  }

  ep.io_thread = std::thread(&SocketEngine::udp_rx_loop, this, ep.if_index);
  {
    std::unique_lock<std::mutex> lock(ep.io_start_mutex);
    ep.io_start_cv.wait(lock, [&ep] { return ep.io_start_complete; });
    if (!ep.io_start_success) {
      throw std::runtime_error("failed to start UDP RX I/O thread");
    }
  }

  DAQIRI_LOG_INFO("UDP {} on {}:{} (port={})",
                  ep.socket_cfg.mode_ == SocketMode::SERVER ? "server" : "client",
                  ep.socket_cfg.mode_ == SocketMode::SERVER ? ep.socket_cfg.local_ip_ : ep.socket_cfg.remote_ip_,
                  ep.socket_cfg.mode_ == SocketMode::SERVER ? ep.socket_cfg.local_port_ : ep.socket_cfg.remote_port_,
                  ep.port);
}

void SocketEngine::tcp_accept_loop(int if_index) {
  if (if_index < 0 || if_index >= static_cast<int>(endpoints_.size())) { return; }
  auto* ep = endpoints_[if_index].get();
  if (ep == nullptr) { return; }

  while (running_.load() && ep->accept_running.load()) {
    sockaddr_in client_addr{};
    socklen_t client_len = sizeof(client_addr);
    int fd = ::accept(ep->listen_fd, reinterpret_cast<sockaddr*>(&client_addr), &client_len);
    if (fd < 0) {
      if (!running_.load() || !ep->accept_running.load()) { break; }
      if (errno == EINTR) { continue; }
      DAQIRI_LOG_WARN("TCP accept failed on {}:{}: {}",
                      ep->socket_cfg.local_ip_,
                      ep->socket_cfg.local_port_,
                      strerror(errno));
      continue;
    }

    apply_socket_int_option(fd, IPPROTO_TCP, TCP_NODELAY, 1, "accepted TCP socket", false);

    auto conn = register_connection(
        fd, ep->port, ep->rx_queue, ep->if_index, true, false, ep->rx_queue_state, true);

    if (conn == nullptr) {
      continue;
    }

    {
      std::lock_guard<std::mutex> lock(state_mutex_);
      if (ep->primary_conn_id == 0) {
        ep->primary_conn_id = conn->conn_id;
        default_connection_by_port_[ep->port] = conn->conn_id;
      }
      server_connections_[endpoint_key(ep->address, ep->socket_cfg.local_port_)].push_back(conn->conn_id);
      server_connections_[endpoint_key(ep->socket_cfg.local_ip_, ep->socket_cfg.local_port_)].push_back(conn->conn_id);
    }

    DAQIRI_LOG_INFO("Accepted TCP connection from {}:{} mapped to port={} queue={} conn_id={}",
                    sockaddr_to_ip(client_addr),
                    ntohs(client_addr.sin_port),
                    ep->port,
                    ep->rx_queue,
                    conn->conn_id);
  }
}

void SocketEngine::tcp_rx_loop(std::shared_ptr<ConnectionState> conn) {
  if (conn == nullptr) { return; }

  size_t max_size = 65536;
  int rx_cpu_core = -1;
  const auto* ep = endpoint_for_port(conn->port);
  if (ep != nullptr && ep->tcp_device_pool) {
    tcp_device_rx_loop(*conn, *ep, pin_socket_rx_thread(ep->rx_cpu_core, conn->port, "TCP"));
    return;
  }
  if (ep != nullptr) {
    max_size = ep->max_packet_size;
    rx_cpu_core = ep->rx_cpu_core;
  }
  bool startup_ok = pin_socket_rx_thread(rx_cpu_core, conn->port, "TCP");
  std::vector<uint8_t> tmp;
  if (startup_ok) {
    try {
      tmp.resize(max_size);
    } catch (const std::exception& e) {
      DAQIRI_LOG_ERROR("TCP RX buffer allocation failed: {}", e.what());
      startup_ok = false;
    }
  }
  {
    std::lock_guard<std::mutex> lock(conn->rx_start_mutex);
    conn->rx_start_success = startup_ok;
    conn->rx_start_complete = true;
  }
  conn->rx_start_cv.notify_one();
  if (!startup_ok) {
    conn->running.store(false);
    if (!conn->runtime_managed) {
      close_tcp_connection(*conn);
    }
    return;
  }

  bool received_fin = false;
  while (running_.load() && conn->running.load()) {
    // Wait for data without consuming it or reserving shared queue capacity.
    // Otherwise an idle peer could reserve the last slot while blocked in
    // recv(), preventing active peers on the same endpoint from making progress.
    uint8_t marker = 0;
    const ssize_t ready = ::recv(conn->fd, &marker, sizeof(marker), MSG_PEEK);
    if (ready == 0) {
      received_fin = true;
      break;
    }
    if (ready < 0) {
      if (errno == EINTR) { continue; }
      if (!running_.load()) { break; }
      DAQIRI_LOG_WARN("TCP recv peek failed on conn_id={}: {}", conn->conn_id, strerror(errno));
      break;
    }

    // Once the application falls behind, stop draining the kernel socket so
    // TCP flow control can propagate backpressure without growing DAQIRI's heap.
    const size_t reserved_packets = reserve_rx_packets(conn->rx_queue, 1, &conn->running);
    if (reserved_packets == 0) {
      break;
    }

    const ssize_t rx = ::recv(conn->fd, tmp.data(), tmp.size(), 0);
    if (rx == 0) {
      cancel_rx_packet_reservation(conn->rx_queue, reserved_packets);
      received_fin = true;
      break;
    }
    if (rx < 0) {
      cancel_rx_packet_reservation(conn->rx_queue, reserved_packets);
      if (errno == EINTR) { continue; }
      if (!running_.load()) { break; }
      DAQIRI_LOG_WARN("TCP recv failed on conn_id={}: {}", conn->conn_id, strerror(errno));
      break;
    }

    // BNO-style behavior: each recv() chunk is surfaced as one DAQIRI packet.
    auto* burst = create_tx_burst_params();
    burst->hdr.hdr.port_id = conn->port;
    burst->hdr.hdr.q_id = conn->queue;
    burst->hdr.hdr.num_pkts = 1;
    burst->hdr.hdr.num_segs = 1;
    burst->pkts[0] = new void*[1];
    burst->pkt_lens[0] = new uint32_t[1];
    auto* payload = new uint8_t[static_cast<size_t>(rx)];
    std::memcpy(payload, tmp.data(), static_cast<size_t>(rx));
    burst->pkts[0][0] = payload;
    burst->pkt_lens[0][0] = static_cast<uint32_t>(rx);
    set_connection_id(burst, conn->conn_id);

    push_rx_burst(conn->rx_queue, burst, reserved_packets);
    rx_pkts_.fetch_add(1);
    rx_bytes_.fetch_add(static_cast<uint64_t>(rx));
    metrics::add_rx(conn->rx_metrics, 1, static_cast<uint64_t>(rx));
  }

  if (received_fin && conn->runtime_managed) {
    std::lock_guard<std::mutex> lock(conn->rx_queue->mutex);
    // Local teardown also wakes recv(). Publish EOF only while RX remains active.
    conn->rx_queue->end_of_stream = running_.load() && conn->running.load();
  }
  conn->running.store(false);
  if (!conn->runtime_managed) {
    close_tcp_connection(*conn);
  }
}

void SocketEngine::udp_rx_loop(int if_index) {
  if (if_index < 0 || if_index >= static_cast<int>(endpoints_.size())) { return; }
  auto* ep = endpoints_[if_index].get();
  if (ep == nullptr) { return; }
  receive_udp(*ep, nullptr, -1);
}

void SocketEngine::receive_udp(EndpointState& endpoint, const std::atomic<bool>* socket_open,
                               int wake_fd) {
  auto* ep = &endpoint;

  bool startup_ok = ep->udp_fd >= 0;
  if (!startup_ok) {
    DAQIRI_LOG_ERROR("UDP RX I/O thread for port {} has no socket", ep->port);
  } else {
    startup_ok = pin_socket_rx_thread(ep->rx_cpu_core, ep->port, "UDP");
  }
  const size_t rx_batch_size = ep->rx_batch_size;
  std::vector<uint8_t> rx_storage;
  std::vector<mmsghdr> msgs;
  std::vector<iovec> iovs;
  std::vector<sockaddr_in> peers;
  if (startup_ok) {
    try {
      rx_storage.resize(ep->max_packet_size * rx_batch_size);
      msgs.resize(rx_batch_size);
      iovs.resize(rx_batch_size);
      peers.resize(rx_batch_size);
    } catch (const std::exception& e) {
      DAQIRI_LOG_ERROR("UDP RX buffer allocation failed: {}", e.what());
      startup_ok = false;
    }
  }
  {
    std::lock_guard<std::mutex> lock(ep->io_start_mutex);
    ep->io_start_success = startup_ok;
    ep->io_start_complete = true;
  }
  ep->io_start_cv.notify_one();
  if (!startup_ok) {
    return;
  }

  for (size_t i = 0; i < rx_batch_size; ++i) {
    iovs[i].iov_base = rx_storage.data() + (i * ep->max_packet_size);
    iovs[i].iov_len = ep->max_packet_size;
    std::memset(&msgs[i], 0, sizeof(mmsghdr));
    msgs[i].msg_hdr.msg_iov = &iovs[i];
    msgs[i].msg_hdr.msg_iovlen = 1;
    msgs[i].msg_hdr.msg_name = &peers[i];
    msgs[i].msg_hdr.msg_namelen = sizeof(sockaddr_in);
  }

  const auto receiving = [&] { return running_.load() && (!socket_open || socket_open->load()); };
  while (receiving()) {
    // Reserve packet capacity before consuming datagrams. Once the application
    // falls behind, leave excess UDP traffic in the kernel socket so its bounded
    // receive buffer drops overflow instead of growing DAQIRI's heap queue.
    const size_t reserved_packets =
        reserve_rx_packets(ep->rx_queue_state, rx_batch_size, socket_open);
    if (reserved_packets == 0) {
      break;
    }

    for (size_t i = 0; i < rx_batch_size; ++i) {
      msgs[i].msg_hdr.msg_namelen = sizeof(sockaddr_in);
    }

    if (wake_fd >= 0) {
      pollfd fds[] = {{ep->udp_fd, POLLIN, 0}, {wake_fd, POLLIN, 0}};
      int ready;
      do {
        ready = ::poll(fds, 2, -1);
      } while (ready < 0 && errno == EINTR && receiving());
      if (ready < 0 || !receiving() || fds[1].revents != 0) {
        cancel_rx_packet_reservation(ep->rx_queue_state, reserved_packets);
        break;
      }
    }
    const int received =
        ::recvmmsg(ep->udp_fd, msgs.data(), static_cast<unsigned int>(reserved_packets),
                   wake_fd >= 0 ? MSG_DONTWAIT : MSG_WAITFORONE, nullptr);
    if (received < 0) {
      cancel_rx_packet_reservation(ep->rx_queue_state, reserved_packets);
      if (errno == EINTR || errno == EAGAIN) {
        continue;
      }
      if (!receiving()) {
        break;
      }
      DAQIRI_LOG_WARN("UDP recvmmsg failed on port {}: {}", ep->port, strerror(errno));
      continue;
    }
    if (!receiving()) {
      cancel_rx_packet_reservation(ep->rx_queue_state, reserved_packets);
      break;
    }
    if (received == 0) {
      cancel_rx_packet_reservation(ep->rx_queue_state, reserved_packets);
      continue;
    }

    if (ep->socket_cfg.mode_ == SocketMode::SERVER && !ep->udp_peer_configured) {
      std::lock_guard<std::mutex> lock(state_mutex_);
      ep->udp_peer_addr = peers[static_cast<size_t>(received - 1)];
      ep->udp_peer_valid = true;
    }

    // One recvmmsg batch becomes one DAQIRI burst. One-packet bursts create a
    // queue lock/unlock and metadata allocation for every UDP datagram.
    auto* burst = create_tx_burst_params();
    burst->hdr.hdr.port_id = ep->port;
    burst->hdr.hdr.q_id = ep->rx_queue;
    burst->hdr.hdr.num_pkts = static_cast<size_t>(received);
    burst->hdr.hdr.num_segs = 1;
    burst->pkts[0] = new void*[static_cast<size_t>(received)];
    burst->pkt_lens[0] = new uint32_t[static_cast<size_t>(received)];

    uint64_t received_bytes = 0;
    for (int i = 0; i < received; ++i) {
      const auto rx = static_cast<size_t>(msgs[static_cast<size_t>(i)].msg_len);
      auto* payload = new uint8_t[rx];
      std::memcpy(payload, iovs[static_cast<size_t>(i)].iov_base, rx);
      burst->pkts[0][i] = payload;
      burst->pkt_lens[0][i] = static_cast<uint32_t>(rx);
      received_bytes += rx;
    }
    set_connection_id(burst, ep->primary_conn_id);

    push_rx_burst(ep->rx_queue_state, burst, reserved_packets);
    rx_pkts_.fetch_add(static_cast<uint64_t>(received));
    rx_bytes_.fetch_add(received_bytes);
    metrics::add_rx(ep->rx_metrics, static_cast<uint64_t>(received), received_bytes);
  }
}

Status SocketEngine::socket_connect_to_server(const std::string& dst_addr, uint16_t dst_port,
                                           uintptr_t* conn_id) {
  return socket_connect_to_server(dst_addr, dst_port, "", conn_id);
}

Status SocketEngine::socket_connect_to_server(const std::string& dst_addr, uint16_t dst_port,
                                           const std::string& src_addr, uintptr_t* conn_id) {
  if (is_roce_protocol()) {
    return rdma_connect_to_server(dst_addr, dst_port, src_addr, conn_id);
  }

  if (conn_id == nullptr) { return Status::INVALID_PARAMETER; }

  EndpointState* endpoint = nullptr;
  for (auto& candidate : endpoints_) {
    if (!candidate || candidate->socket_cfg.mode_ != SocketMode::CLIENT) {
      continue;
    }
    if (!endpoint) {
      endpoint = candidate.get();
    }
    const auto& config = candidate->socket_cfg;
    if (config.remote_ip_ == dst_addr && config.remote_port_ == dst_port &&
        (src_addr.empty() || src_addr == config.local_ip_)) {
      endpoint = candidate.get();
      std::lock_guard<std::mutex> lock(state_mutex_);
      const auto it = connections_.find(endpoint->primary_conn_id);
      if (it != connections_.end() && it->second &&
          (it->second->is_udp || it->second->running.load())) {
        *conn_id = endpoint->primary_conn_id;
        return Status::SUCCESS;
      }
      break;
    }
  }
  if (!endpoint) {
    return Status::INVALID_PARAMETER;
  }

  if (cfg_.common_.protocol == SocketProtocol::TCP) {
    auto conn = create_tcp_client_connection(*endpoint, dst_addr, dst_port, src_addr, 0, true);
    if (!conn) {
      return Status::CONNECT_FAILURE;
    }
    *conn_id = conn->conn_id;
    return Status::SUCCESS;
  }

  if (cfg_.common_.protocol == SocketProtocol::UDP) {
    sockaddr_in dst{};
    if (!parse_ipv4_addr(dst_addr, dst_port, &dst)) {
      return Status::INVALID_PARAMETER;
    }
    if (::connect(endpoint->udp_fd, reinterpret_cast<sockaddr*>(&dst), sizeof(dst)) != 0) {
      DAQIRI_LOG_ERROR("UDP connect failed for {}:{}: {}", dst_addr, dst_port, strerror(errno));
      return Status::CONNECT_FAILURE;
    }
    endpoint->socket_cfg.remote_ip_ = dst_addr;
    endpoint->socket_cfg.remote_port_ = dst_port;
    *conn_id = endpoint->primary_conn_id;
    return Status::SUCCESS;
  }

  return Status::INVALID_PARAMETER;
}

Status SocketEngine::socket_get_port_queue(uintptr_t conn_id, uint16_t* port, uint16_t* queue) {
  if (is_roce_protocol()) {
    return rdma_get_port_queue(conn_id, port, queue);
  }

  if (port == nullptr || queue == nullptr) { return Status::INVALID_PARAMETER; }
  if (is_runtime_socket_id(conn_id)) {
    const auto socket = find_runtime_socket(conn_id);
    if (!socket || socket->listener || !socket->open.load()) {
      return Status::INVALID_PARAMETER;
    }
    const auto* profile = deferred_socket_profile();
    *port = profile->port;
    *queue = profile->rx_queue;
    return Status::SUCCESS;
  }

  std::lock_guard<std::mutex> lock(state_mutex_);
  auto it = connections_.find(conn_id);
  if (it == connections_.end()) { return Status::INVALID_PARAMETER; }

  *port = it->second->port;
  *queue = it->second->queue;
  return Status::SUCCESS;
}

Status SocketEngine::socket_get_server_conn_id(const std::string& server_addr, uint16_t server_port,
                                            uintptr_t* conn_id) {
  if (is_roce_protocol()) {
    return rdma_get_server_conn_id(server_addr, server_port, conn_id);
  }

  if (conn_id == nullptr) { return Status::INVALID_PARAMETER; }

  std::lock_guard<std::mutex> lock(state_mutex_);
  auto it = server_connections_.find(endpoint_key(server_addr, server_port));
  if (it == server_connections_.end() || it->second.empty()) { return Status::NULL_PTR; }

  for (auto maybe_conn : it->second) {
    if (connections_.find(maybe_conn) != connections_.end()) {
      *conn_id = maybe_conn;
      return Status::SUCCESS;
    }
  }

  return Status::NULL_PTR;
}

Status SocketEngine::socket_setsockopt(uintptr_t conn_id,
                                       int level,
                                       int optname,
                                       const void* optval,
                                       size_t optlen) {
  if (is_roce_protocol()) {
    DAQIRI_LOG_ERROR("socket_setsockopt is not supported for protocol=roce");
    return Status::NOT_SUPPORTED;
  }
  if (optval == nullptr && optlen != 0) { return Status::INVALID_PARAMETER; }
  if (is_runtime_socket_id(conn_id)) {
    const auto socket = find_runtime_socket(conn_id);
    if (!socket) {
      return Status::INVALID_PARAMETER;
    }
    std::lock_guard<std::mutex> lock(socket->io_mutex);
    if (!socket->open.load()) {
      return Status::INVALID_PARAMETER;
    }
    return ::setsockopt(socket->fd, level, optname, optval, static_cast<socklen_t>(optlen)) == 0
               ? Status::SUCCESS
               : Status::GENERIC_FAILURE;
  }

  std::shared_ptr<ConnectionState> conn;
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    auto it = connections_.find(conn_id);
    if (it == connections_.end() || it->second == nullptr) {
      return Status::INVALID_PARAMETER;
    }
    conn = it->second;
  }

  if (conn->fd < 0) {
    DAQIRI_LOG_ERROR("socket_setsockopt called for closed conn_id={}", conn_id);
    return Status::CONNECT_FAILURE;
  }

  if (::setsockopt(conn->fd,
                   level,
                   optname,
                   optval,
                   static_cast<socklen_t>(optlen)) != 0) {
    DAQIRI_LOG_ERROR("setsockopt(conn_id={}, level={}, optname={}) failed: {}",
                     conn_id,
                     level,
                     optname,
                     strerror(errno));
    return Status::GENERIC_FAILURE;
  }

  return Status::SUCCESS;
}

Status SocketEngine::rdma_connect_to_server(const std::string& dst_addr, uint16_t dst_port,
                                         uintptr_t* conn_id) {
#if DAQIRI_ENGINE_RDMA
  if (!is_roce_protocol() || roce_engine_ == nullptr) {
    return roce_not_initialized("rdma_connect_to_server");
  }
  return roce_engine_->rdma_connect_to_server(dst_addr, dst_port, conn_id);
#else
  return roce_not_initialized("rdma_connect_to_server");
#endif
}

Status SocketEngine::rdma_connect_to_server(const std::string& dst_addr, uint16_t dst_port,
                                         const std::string& src_addr, uintptr_t* conn_id) {
#if DAQIRI_ENGINE_RDMA
  if (!is_roce_protocol() || roce_engine_ == nullptr) {
    return roce_not_initialized("rdma_connect_to_server");
  }
  return roce_engine_->rdma_connect_to_server(dst_addr, dst_port, src_addr, conn_id);
#else
  return roce_not_initialized("rdma_connect_to_server");
#endif
}

Status SocketEngine::rdma_get_port_queue(uintptr_t conn_id, uint16_t* port, uint16_t* queue) {
#if DAQIRI_ENGINE_RDMA
  if (!is_roce_protocol() || roce_engine_ == nullptr) {
    return roce_not_initialized("rdma_get_port_queue");
  }
  return roce_engine_->rdma_get_port_queue(conn_id, port, queue);
#else
  return roce_not_initialized("rdma_get_port_queue");
#endif
}

Status SocketEngine::rdma_get_server_conn_id(const std::string& server_addr, uint16_t server_port,
                                          uintptr_t* conn_id) {
#if DAQIRI_ENGINE_RDMA
  if (!is_roce_protocol() || roce_engine_ == nullptr) {
    return roce_not_initialized("rdma_get_server_conn_id");
  }
  return roce_engine_->rdma_get_server_conn_id(server_addr, server_port, conn_id);
#else
  return roce_not_initialized("rdma_get_server_conn_id");
#endif
}

Status SocketEngine::rdma_set_header(BurstParams* burst, RDMAOpCode op_code, uintptr_t conn_id,
                                     bool is_server, int num_pkts, uint64_t wr_id,
                                     const std::string& local_mr_name, uint32_t immediate_data) {
#if DAQIRI_ENGINE_RDMA
  if (!is_roce_protocol() || roce_engine_ == nullptr) {
    return roce_not_initialized("rdma_set_header");
  }
  return roce_engine_->rdma_set_header(burst, op_code, conn_id, is_server, num_pkts, wr_id,
                                       local_mr_name, immediate_data);
#else
  return roce_not_initialized("rdma_set_header");
#endif
}

Status SocketEngine::rdma_get_memory_region(uintptr_t conn_id, const std::string& mr_name,
                                            RDMAMemoryRegion* region) {
#if DAQIRI_ENGINE_RDMA
  if (!is_roce_protocol() || roce_engine_ == nullptr) {
    return roce_not_initialized("rdma_get_memory_region");
  }
  return roce_engine_->rdma_get_memory_region(conn_id, mr_name, region);
#else
  return roce_not_initialized("rdma_get_memory_region");
#endif
}

Status SocketEngine::rdma_set_remote_memory(BurstParams* burst, const RDMAMemoryRegion& region,
                                            uint64_t offset) {
#if DAQIRI_ENGINE_RDMA
  if (!is_roce_protocol() || roce_engine_ == nullptr) {
    return roce_not_initialized("rdma_set_remote_memory");
  }
  return roce_engine_->rdma_set_remote_memory(burst, region, offset);
#else
  return roce_not_initialized("rdma_set_remote_memory");
#endif
}

Status SocketEngine::rdma_get_immediate_data(BurstParams* burst, uint32_t* immediate_data,
                                             uint32_t* write_length) {
#if DAQIRI_ENGINE_RDMA
  if (!is_roce_protocol() || roce_engine_ == nullptr) {
    return roce_not_initialized("rdma_get_immediate_data");
  }
  return roce_engine_->rdma_get_immediate_data(burst, immediate_data, write_length);
#else
  return roce_not_initialized("rdma_get_immediate_data");
#endif
}

RDMAOpCode SocketEngine::rdma_get_opcode(BurstParams* burst) {
#if DAQIRI_ENGINE_RDMA
  if (!is_roce_protocol() || roce_engine_ == nullptr) {
    DAQIRI_LOG_ERROR("rdma_get_opcode is only valid with roce:// endpoints");
    return RDMAOpCode::INVALID;
  }
  return roce_engine_->rdma_get_opcode(burst);
#else
  DAQIRI_LOG_ERROR("rdma_get_opcode is only valid with roce:// endpoints");
  return RDMAOpCode::INVALID;
#endif
}

}  // namespace daqiri
