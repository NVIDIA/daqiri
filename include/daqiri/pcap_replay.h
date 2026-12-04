/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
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

enum class PcapReplayTiming { AS_FAST_AS_POSSIBLE, RATE, CAPTURE };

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
  double rate_mbps = 0;  // Ethernet frame megabits per second in RATE mode.
  double speed = 1;      // Capture speed multiplier in CAPTURE mode.
  uint64_t repetitions = 1;
  bool loop = false;
  PcapReplayOverrides overrides;
  std::function<bool()> stop_requested;  // Called on the replay thread. Must not throw.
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
 * Stream a classic Ethernet PCAP into a static raw TX queue on the active engine.
 * The caller exclusively owns the queue for the call and keeps its configuration
 * and engine stable. For direct TX call from the queue's owning thread.
 *
 * Completion, cancellation and errors all leave previously submitted packets
 * with the engine. Call wait_for_tx_idle() before shutting down when delivery
 * of the final submissions matters. Skips and submission failures are reported
 * separately. Cancellation is reported with SUCCESS and cancelled == true.
 */
PcapReplayResult replay_pcap(const PcapReplayOptions& options);

}  // namespace daqiri
