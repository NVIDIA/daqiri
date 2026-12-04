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

#include "pcap_replay_internal.h"

#include <algorithm>
#include <cstring>
#include <thread>

#include <daqiri/daqiri.h>

#include "engine.h"

namespace daqiri {
namespace {

PcapReplayResult failure(Status status, std::string message) {
  PcapReplayResult result;
  result.status = status;
  result.error = std::move(message);
  return result;
}

bool rewrites_source_mac(const TxQueueConfig& queue) {
  const auto& offloads = queue.common_.offloads_;
  return std::find(offloads.begin(), offloads.end(), "tx_eth_src") != offloads.end();
}

Status submit_frames(uint16_t port, uint16_t queue, const detail::ReplayFrames& frames,
                     size_t count, uint64_t tx_time_ns) {
  auto* burst = create_tx_burst_params();
  if (burst == nullptr) return Status::NO_FREE_BURST_BUFFERS;
  set_header(burst, port, queue, count, 1);
  const auto allocation = get_tx_packet_burst(burst);
  if (allocation != Status::SUCCESS) {
    free_tx_metadata(burst);
    return allocation;
  }
  for (size_t index = 0; index < count; ++index) {
    const auto& frame = frames[index];
    auto* dst = get_segment_packet_ptr(burst, 0, index);
    if (dst == nullptr) {
      free_all_packets_and_burst_tx(burst);
      return Status::INTERNAL_ERROR;
    }
    std::memcpy(dst, frame.data(), frame.size());
    const auto status = set_packet_lengths(burst, index, {static_cast<int>(frame.size())});
    if (status != Status::SUCCESS) {
      free_all_packets_and_burst_tx(burst);
      return status;
    }
  }

  if (tx_time_ns != 0) {
    const auto status = set_packet_tx_time(burst, 0, tx_time_ns);
    if (status != Status::SUCCESS) {
      free_all_packets_and_burst_tx(burst);
      return status;
    }
  }

  const auto sent = send_tx_burst(burst);
  // Both raw engines consume the burst on success and handoff-ring overflow.
  if (sent != Status::SUCCESS && sent != Status::NO_SPACE_AVAILABLE) {
    free_all_packets_and_burst_tx(burst);
  }
  return sent;
}

}  // namespace

PcapReplayResult replay_pcap(const PcapReplayOptions& options) {
  auto error = detail::validate_pcap_replay_options(options);
  if (!error.empty()) return failure(Status::INVALID_PARAMETER, std::move(error));
  auto* engine = get_active_engine();
  if (!engine) return failure(Status::NOT_READY, "initialize DAQIRI before PCAP replay");

  const auto& config = engine->config();
  const auto engine_type = config.common_.engine_type;
  if (config.common_.stream_type != StreamType::RAW ||
      (engine_type != EngineType::DPDK && engine_type != EngineType::IBVERBS)) {
    return failure(Status::NOT_SUPPORTED, "PCAP replay requires the raw ibverbs or DPDK engine");
  }
  const auto port = get_port_id(options.interface_name);
  const auto interface = std::find_if(config.ifs_.begin(), config.ifs_.end(),
                                      [port](const auto& item) { return item.port_id_ == port; });
  if (interface == config.ifs_.end()) {
    return failure(Status::INVALID_PARAMETER, "unknown TX interface " + options.interface_name);
  }
  const auto& tx = interface->tx_;
  if (options.timing == PcapReplayTiming::CAPTURE_HARDWARE &&
      (!tx.accurate_send_ || config.common_.loopback_ == LoopbackType::LOOPBACK_TYPE_SW)) {
    return failure(Status::NOT_SUPPORTED,
                   "hardware capture timing requires tx.accurate_send: true on a physical TX port");
  }
  const auto queue = std::find_if(tx.queues_.begin(), tx.queues_.end(), [&](const auto& item) {
    return item.common_.id_ == options.queue_id;
  });
  if (queue == tx.queues_.end() ||
      (engine_type == EngineType::DPDK && queue->common_.name_.rfind("UNUSED_TX_P", 0) == 0)) {
    return failure(Status::INVALID_PARAMETER, "no configured TX queue " +
                                                  std::to_string(options.queue_id) + " on " +
                                                  options.interface_name);
  }
  const auto& regions = queue->common_.mrs_;
  if (regions.size() != 1) {
    return failure(Status::NOT_SUPPORTED, "PCAP replay requires a single-region TX queue");
  }
  const auto region = config.mrs_.find(regions.front());
  if (region == config.mrs_.end() || (region->second.kind_ != MemoryKind::HOST &&
                                      region->second.kind_ != MemoryKind::HOST_PINNED &&
                                      region->second.kind_ != MemoryKind::HUGE)) {
    return failure(Status::NOT_SUPPORTED, "PCAP replay requires a host-backed TX memory region");
  }
  if (!tx.flows_.empty() || queue->pacing_mbps_ != 0 || rewrites_source_mac(*queue) ||
      (engine_type == EngineType::DPDK &&
       std::any_of(tx.queues_.begin(), tx.queues_.end(), rewrites_source_mac))) {
    return failure(Status::NOT_SUPPORTED,
                   "PCAP replay requires TX without transforms, tx_eth_src, or hardware pacing");
  }
  if (queue->common_.batch_size_ <= 0 || region->second.buf_size_ == 0) {
    return failure(Status::INVALID_PARAMETER, "TX batch size and buffer size must be positive");
  }
  // DPDK mbuf data-room sizes are 16-bit, including the headroom added at init.
  if (engine_type == EngineType::DPDK &&
      (region->second.buf_size_ > UINT16_MAX || region->second.adj_size_ > UINT16_MAX)) {
    return failure(Status::INVALID_PARAMETER, "TX region exceeds the DPDK mbuf size limit");
  }
  const int batch_limit =
      queue->poll_mode_ == QueuePollMode::DIRECT ? 1 : std::min(queue->common_.batch_size_, 256);

  const detail::ReplayIo io{
      detail::ReplayClock::now,
      [](auto deadline) { std::this_thread::sleep_until(deadline); },
      [&](const auto& frames, size_t count, uint64_t tx_time_ns) {
        return submit_frames(static_cast<uint16_t>(port), options.queue_id, frames, count,
                             tx_time_ns);
      },
      [] {
        using namespace std::chrono;
        return static_cast<uint64_t>(
            duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count());
      },
  };
  return detail::run_pcap_replay(options, region->second.buf_size_, batch_limit, io);
}

}  // namespace daqiri
