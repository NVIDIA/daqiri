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
  // Raw TX consumes the burst on success and handoff-ring overflow.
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

  PcapReplayTarget target{};
  const auto status = engine->resolve_pcap_replay_target(options, target, error);
  if (status != Status::SUCCESS) return failure(status, std::move(error));

  const detail::ReplayIo io{
      detail::ReplayClock::now,
      [](auto deadline) { std::this_thread::sleep_until(deadline); },
      [&](const auto& frames, size_t count, uint64_t tx_time_ns) {
        return submit_frames(target.port_id, options.queue_id, frames, count, tx_time_ns);
      },
      [] {
        using namespace std::chrono;
        return static_cast<uint64_t>(
            duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count());
      },
  };
  return detail::run_pcap_replay(options, target.max_frame_bytes,
                                 std::min<size_t>(target.max_batch, 256), io);
}

}  // namespace daqiri
