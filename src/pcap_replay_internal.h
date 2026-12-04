/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <chrono>
#include <vector>

#include <daqiri/pcap_replay.h>

namespace daqiri::detail {

using ReplayClock = std::chrono::steady_clock;
using ReplayFrames = std::vector<std::vector<uint8_t>>;

struct ReplayIo {
  std::function<ReplayClock::time_point()> now;
  std::function<void(ReplayClock::time_point)> sleep_until;
  // The sink submits the entire prefix atomically or leaves it available to retry.
  // A nonzero third argument schedules transmission at that epoch nanosecond.
  std::function<Status(const ReplayFrames&, size_t, uint64_t)> submit;
  std::function<uint64_t()> realtime_ns;
};

std::string validate_pcap_replay_options(const PcapReplayOptions& options);
PcapReplayResult run_pcap_replay(const PcapReplayOptions& options, size_t max_frame_bytes,
                                 size_t max_batch, const ReplayIo& io);

}  // namespace daqiri::detail
