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

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

#include <daqiri/status.h>

namespace daqiri {

enum class PcapReplayTiming { AS_FAST_AS_POSSIBLE, FIXED_RATE, CAPTURE, CAPTURE_HARDWARE };

struct PcapReplayOverrides {
  // MAC and IPv4 addresses are in network byte order. Ports are in host byte order.
  std::optional<std::array<uint8_t, 6>> src_mac, dst_mac;
  std::optional<std::array<uint8_t, 4>> src_ip, dst_ip;
  std::optional<uint16_t> src_port, dst_port;
};

struct PcapReplayOptions {
  std::string capture_path;
  std::string interface_name;
  uint16_t queue_id = 0;
  PcapReplayTiming timing = PcapReplayTiming::AS_FAST_AS_POSSIBLE;
  double rate_mbps = 0;  // Ethernet frame megabits per second in FIXED_RATE mode.
  double speed = 1;      // Capture speed multiplier in either capture timing mode.
  uint64_t repetitions = 1;
  bool loop = false;
  PcapReplayOverrides overrides;
  std::function<bool()> stop_requested;  // Called on the replay thread. Must not throw.
  // Use the file's original epoch times. Requires one pass at 1x and a future start time.
  bool use_capture_epoch = false;
};

enum class PcapReplaySkipReason {
  TRUNCATED_CAPTURE,
  UNSUPPORTED_ETHERTYPE,
  IPV4_OPTIONS,
  FRAGMENTED_IPV4,
  NON_UDP,
  MALFORMED_PACKET,
  FRAME_TOO_LARGE,
  COUNT,
};

struct PcapReplaySkips {
  uint64_t records = 0;
  uint64_t first_record = 0;  // One-based index within the capture.
};

struct PcapReplayResult {
  Status status = Status::SUCCESS;
  std::string error;
  uint64_t packets_submitted = 0;
  uint64_t bytes_submitted = 0;
  uint64_t completed_passes = 0;
  uint64_t tx_retries = 0;
  uint64_t tx_failed_packets = 0;  // Packets in a batch that could not be submitted.
  bool cancelled = false;
  std::array<PcapReplaySkips, static_cast<std::size_t>(PcapReplaySkipReason::COUNT)> skips{};
};

/**
 * Stream a classic Ethernet PCAP into a static TX queue on the raw ibverbs engine.
 * The caller exclusively owns the queue for the call and keeps its configuration
 * and engine stable. For direct TX call from the queue's owning thread.
 * CAPTURE uses software timing. CAPTURE_HARDWARE requires tx.accurate_send and
 * a NIC clock synchronized with CLOCK_REALTIME.
 *
 * Completion, cancellation and errors all leave previously submitted packets
 * with the engine. Call wait_for_tx_idle() before shutting down when delivery
 * of the final submissions matters. Skips and submission failures are reported
 * separately. Cancellation is reported with SUCCESS and cancelled == true.
 */
PcapReplayResult replay_pcap(const PcapReplayOptions& options);

}  // namespace daqiri
