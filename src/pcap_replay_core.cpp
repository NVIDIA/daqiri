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

#include <linux/if_ether.h>
#include <netinet/in.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>

namespace daqiri::detail {
namespace {

using namespace std::chrono;
using SkipReason = PcapReplaySkipReason;
using TimePoint = ReplayClock::time_point;

constexpr auto kStallTimeout = seconds(5);
constexpr auto kRetryDelay = microseconds(100);
constexpr auto kStopPollInterval = milliseconds(25);
// Keep WAIT targets inside the NIC's cyclic scheduling window and bound queued
// future work when replay stops, even for captures with long gaps.
constexpr auto kHardwareLookahead = nanoseconds(milliseconds(100)).count();
constexpr size_t kIpv4HeaderBytes = 20;
constexpr size_t kUdpHeaderBytes = 8;
constexpr size_t kUdpOffset = ETH_HLEN + kIpv4HeaderBytes;
constexpr size_t kMaxIpv4Frame = ETH_HLEN + UINT16_MAX;

struct ReplayError : std::runtime_error {
  ReplayError(Status status, const std::string& message)
      : std::runtime_error(message), status(status) {}
  Status status;
};

uint32_t read_pcap_int(const uint8_t* data, int size, bool little_endian) {
  uint32_t value = 0;
  for (int index = 0; index < size; ++index) {
    value = (value << 8) | data[little_endian ? size - 1 - index : index];
  }
  return value;
}

uint16_t read_be16(const uint8_t* data) {
  return (static_cast<uint16_t>(data[0]) << 8) | data[1];
}

void write_be16(uint8_t* data, uint16_t value) {
  data[0] = static_cast<uint8_t>(value >> 8);
  data[1] = static_cast<uint8_t>(value);
}

uint32_t sum_words(const uint8_t* data, size_t size, uint32_t sum = 0) {
  for (; size >= 2; size -= 2, data += 2) {
    sum += read_be16(data);
  }
  if (size != 0) {
    sum += static_cast<uint32_t>(*data) << 8;
  }
  return sum;
}

uint16_t finish_checksum(uint32_t sum) {
  while (sum >> 16) {
    sum = (sum & 0xffffU) + (sum >> 16);
  }
  return static_cast<uint16_t>(~sum);
}

std::optional<SkipReason> validate_and_rewrite(std::vector<uint8_t>& frame,
                                               const PcapReplayOverrides& overrides) {
  if (frame.size() < ETH_HLEN) return SkipReason::MALFORMED_PACKET;
  if (read_be16(frame.data() + 12) != ETH_P_IP) return SkipReason::UNSUPPORTED_ETHERTYPE;
  if (frame.size() < kUdpOffset) return SkipReason::MALFORMED_PACKET;

  auto* ip = frame.data() + ETH_HLEN;
  const size_t ip_length = read_be16(ip + 2);
  if ((ip[0] >> 4) != 4 || (ip[0] & 0xf) < 5 || ip_length < kIpv4HeaderBytes ||
      ip_length > frame.size() - ETH_HLEN) {
    return SkipReason::MALFORMED_PACKET;
  }
  if ((ip[0] & 0xf) != 5) return SkipReason::IPV4_OPTIONS;
  // More Fragments and fragment offset. Don't Fragment is allowed.
  if ((read_be16(ip + 6) & 0x3fff) != 0) return SkipReason::FRAGMENTED_IPV4;
  if (ip[9] != IPPROTO_UDP) return SkipReason::NON_UDP;

  const size_t udp_length = ip_length - kIpv4HeaderBytes;
  auto* udp = frame.data() + kUdpOffset;
  if (udp_length < kUdpHeaderBytes || read_be16(udp + 4) != udp_length ||
      frame.size() > std::max(ETH_HLEN + ip_length, size_t{ETH_ZLEN})) {
    return SkipReason::MALFORMED_PACKET;
  }

  if (overrides.dst_mac)
    std::copy(overrides.dst_mac->begin(), overrides.dst_mac->end(), frame.data());
  if (overrides.src_mac)
    std::copy(overrides.src_mac->begin(), overrides.src_mac->end(), frame.data() + 6);
  if (overrides.src_ip) std::copy(overrides.src_ip->begin(), overrides.src_ip->end(), ip + 12);
  if (overrides.dst_ip) std::copy(overrides.dst_ip->begin(), overrides.dst_ip->end(), ip + 16);
  if (overrides.src_port) write_be16(udp, *overrides.src_port);
  if (overrides.dst_port) write_be16(udp + 2, *overrides.dst_port);

  const bool ip_changed = overrides.src_ip || overrides.dst_ip;
  if (ip_changed) {
    write_be16(ip + 10, 0);
    write_be16(ip + 10, finish_checksum(sum_words(ip, kIpv4HeaderBytes)));
  }
  if (ip_changed || overrides.src_port || overrides.dst_port) {
    write_be16(udp + 6, 0);
    const uint32_t pseudo_header_sum = sum_words(ip + 12, 8) + IPPROTO_UDP + udp_length;
    const uint16_t checksum = finish_checksum(sum_words(udp, udp_length, pseudo_header_sum));
    write_be16(udp + 6, checksum == 0 ? 0xffff : checksum);
  }
  return std::nullopt;
}

class PcapReader {
 public:
  explicit PcapReader(const std::string& path) : path_(path) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) {
      fail(Status::GENERIC_FAILURE, "expected a readable regular PCAP file");
    }
    input_.open(path, std::ios::binary);
    if (!input_) fail(Status::GENERIC_FAILURE, "could not open PCAP file");

    std::array<uint8_t, 24> header{};
    if (!input_.read(reinterpret_cast<char*>(header.data()), header.size())) {
      fail(Status::GENERIC_FAILURE, "incomplete PCAP global header");
    }
    switch (read_pcap_int(header.data(), 4, false)) {
      case 0xa1b2c3d4:
        break;
      case 0xd4c3b2a1:
        little_endian_ = true;
        break;
      case 0xa1b23c4d:
        nanosecond_ = true;
        break;
      case 0x4d3cb2a1:
        little_endian_ = nanosecond_ = true;
        break;
      case 0x0a0d0d0a:
        fail(Status::NOT_SUPPORTED, "PCAPNG is unsupported, expected classic PCAP");
      default:
        fail(Status::NOT_SUPPORTED, "unsupported capture magic, expected classic PCAP");
    }
    if (decode(header.data() + 4, 2) != 2 || decode(header.data() + 6, 2) != 4) {
      fail(Status::NOT_SUPPORTED, "unsupported classic PCAP version, expected 2.4");
    }
    snaplen_ = decode(header.data() + 16, 4);
    if (snaplen_ == 0) fail(Status::GENERIC_FAILURE, "PCAP snaplen is zero");
    const auto linktype = decode(header.data() + 20, 4);
    if (linktype != 1) {
      fail(Status::NOT_SUPPORTED, "unsupported PCAP link type or flags (" +
                                      std::to_string(linktype) +
                                      "), expected Ethernet without FCS");
    }
  }

  void rewind() {
    input_.clear();
    input_.seekg(24);
    if (!input_) fail(Status::GENERIC_FAILURE, "could not rewind PCAP file");
    record_index_ = 0;
  }

  struct Record {
    uint64_t timestamp_ns = 0;
    std::optional<SkipReason> skip;
  };

  // Empty optional means clean EOF. Skipped bodies still have to exist in the file.
  std::optional<Record> read(std::vector<uint8_t>& frame, size_t frame_limit) {
    std::array<uint8_t, 16> header{};
    if (!input_.read(reinterpret_cast<char*>(header.data()), header.size())) {
      if (input_.eof() && !input_.bad() && input_.gcount() == 0) return std::nullopt;
      ++record_index_;
      fail(Status::GENERIC_FAILURE, "incomplete or unreadable record header");
    }
    ++record_index_;
    const auto subsecond = decode(header.data() + 4, 4);
    const auto captured = decode(header.data() + 8, 4);
    const auto original = decode(header.data() + 12, 4);
    if (captured > snaplen_ || captured > original) {
      fail(Status::GENERIC_FAILURE, "invalid captured length for snaplen or original length");
    }
    if (subsecond >= (nanosecond_ ? 1000000000U : 1000000U)) {
      fail(Status::GENERIC_FAILURE, "invalid fractional timestamp");
    }
    Record record;
    record.timestamp_ns =
        decode(header.data(), 4) * 1000000000ULL + subsecond * (nanosecond_ ? 1ULL : 1000ULL);
    if (captured < original || captured > frame_limit) {
      record.skip =
          captured < original ? SkipReason::TRUNCATED_CAPTURE : SkipReason::FRAME_TOO_LARGE;
      input_.ignore(captured);
      if (input_.gcount() != captured || input_.bad()) {
        fail(Status::GENERIC_FAILURE, "incomplete or unreadable record body");
      }
    } else {
      frame.resize(captured);
      if (captured && !input_.read(reinterpret_cast<char*>(frame.data()), captured)) {
        fail(Status::GENERIC_FAILURE, "incomplete or unreadable record body");
      }
    }
    return record;
  }

  uint64_t record_index() const {
    return record_index_;
  }

 private:
  [[noreturn]] void fail(Status status, const std::string& message) const {
    auto location = path_;
    if (record_index_ != 0) location += " record " + std::to_string(record_index_);
    throw ReplayError(status, location + ": " + message);
  }

  uint32_t decode(const uint8_t* data, int size) const {
    return read_pcap_int(data, size, little_endian_);
  }

  std::string path_;
  std::ifstream input_;
  uint64_t record_index_ = 0;
  uint32_t snaplen_ = 0;
  bool little_endian_ = false;
  bool nanosecond_ = false;
};

TimePoint add_nanoseconds(TimePoint start, long double interval_ns) {
  const auto rounded_ns = std::ceil(interval_ns);
  using FractionalNanoseconds = duration<long double, std::nano>;
  const auto available = FractionalNanoseconds(TimePoint::max().time_since_epoch()).count() -
                         FractionalNanoseconds(start.time_since_epoch()).count();
  if (rounded_ns >= static_cast<long double>(std::numeric_limits<int64_t>::max()) ||
      rounded_ns >= available) {
    throw ReplayError(Status::INVALID_PARAMETER, "replay timing interval exceeds the clock range");
  }
  return start +
         duration_cast<ReplayClock::duration>(nanoseconds(static_cast<int64_t>(rounded_ns)));
}

uint64_t add_epoch_nanoseconds(uint64_t start, long double interval_ns) {
  const auto rounded_ns = std::ceil(interval_ns);
  if (rounded_ns >= static_cast<long double>(UINT64_MAX - start)) {
    throw ReplayError(Status::INVALID_PARAMETER, "replay timing interval exceeds the epoch range");
  }
  return start + static_cast<uint64_t>(rounded_ns);
}

class ReplayRun {
 public:
  ReplayRun(const PcapReplayOptions& options, const ReplayIo& io, PcapReplayResult& result)
      : options_(options), io_(io), result_(result) {}

  bool stopped() {
    if (!result_.cancelled && options_.stop_requested) {
      result_.cancelled = options_.stop_requested();
    }
    return result_.cancelled;
  }

  void start_pass() {
    first_timestamp_.reset();
  }

  bool submit(const ReplayFrames& frames, size_t count, uint64_t bytes, uint64_t timestamp) {
    const auto timing = options_.timing;
    const bool hardware = timing == PcapReplayTiming::CAPTURE_HARDWARE;
    const bool software_relative =
        timing == PcapReplayTiming::CAPTURE && !options_.use_capture_epoch;
    const bool first_capture_packet = software_relative && !first_timestamp_;
    auto release_time = io_.now();
    long double rate_interval_ns = 0;
    uint64_t hardware_target = 0;
    if (hardware || options_.use_capture_epoch) {
      const auto now = io_.realtime_ns();
      const auto target = epoch_target(timestamp, now);
      if (!wait_for_epoch(target, hardware ? kHardwareLookahead : 0)) return false;
      if (hardware) hardware_target = target;
    } else if (software_relative && first_timestamp_) {
      last_timestamp_ = std::max(last_timestamp_, timestamp);
      release_time = add_nanoseconds(
          pass_start_,
          static_cast<long double>(last_timestamp_ - *first_timestamp_) / options_.speed);
    } else if (timing == PcapReplayTiming::FIXED_RATE) {
      rate_interval_ns = 8000.L * bytes / options_.rate_mbps;
      release_time = std::max(release_time, next_rate_time_);
      // Validate the pacing interval before submitting the packet.
      (void)add_nanoseconds(release_time, rate_interval_ns);
    }
    if (!wait_until(release_time)) return false;

    const auto retry_deadline = io_.now() + kStallTimeout;
    while (!stopped()) {
      if (hardware && io_.realtime_ns() >= hardware_target) {
        result_.tx_failed_packets += count;
        throw ReplayError(Status::NOT_READY,
                          "missed hardware replay deadline before TX submission");
      }
      const auto attempted_at = io_.now();
      const auto status = io_.submit(frames, count, hardware_target);
      if (status == Status::SUCCESS) {
        result_.packets_submitted += count;
        result_.bytes_submitted += bytes;
        if (hardware) last_hardware_target_ = hardware_target;
        if (first_capture_packet) {
          first_timestamp_ = last_timestamp_ = timestamp;
          pass_start_ = attempted_at;
        }
        if (timing == PcapReplayTiming::FIXED_RATE) {
          next_rate_time_ = add_nanoseconds(attempted_at, rate_interval_ns);
        }
        return true;
      }
      if (status != Status::NO_FREE_BURST_BUFFERS && status != Status::NO_FREE_PACKET_BUFFERS &&
          status != Status::NO_SPACE_AVAILABLE) {
        result_.tx_failed_packets += count;
        if (hardware && status == Status::NOT_SUPPORTED) {
          throw ReplayError(status, "the TX queue does not support hardware packet scheduling");
        }
        throw ReplayError(status, "DAQIRI TX submission failed (status " +
                                      std::to_string(static_cast<int>(status)) + ")");
      }
      if (io_.now() >= retry_deadline) {
        result_.tx_failed_packets += count;
        throw ReplayError(Status::NOT_READY, "DAQIRI TX made no progress for five seconds");
      }
      ++result_.tx_retries;
      if (!wait_until(std::min(io_.now() + kRetryDelay, retry_deadline))) return false;
    }
    return false;
  }

 private:
  uint64_t epoch_target(uint64_t timestamp, uint64_t now) {
    if (!first_timestamp_) {
      if (options_.use_capture_epoch && timestamp <= now) {
        throw ReplayError(Status::INVALID_PARAMETER, "first capture timestamp is in the past");
      }
      first_timestamp_ = last_timestamp_ = timestamp;
      if (!options_.use_capture_epoch) {
        pass_epoch_ =
            std::max(add_epoch_nanoseconds(now, kHardwareLookahead), last_hardware_target_);
      }
    }
    if (options_.use_capture_epoch) {
      if (timestamp < last_timestamp_) {
        throw ReplayError(Status::INVALID_PARAMETER, "capture epoch timestamps must be in order");
      }
      last_timestamp_ = timestamp;
      return timestamp;
    }
    last_timestamp_ = std::max(last_timestamp_, timestamp);
    return add_epoch_nanoseconds(
        pass_epoch_,
        static_cast<long double>(last_timestamp_ - *first_timestamp_) / options_.speed);
  }

  bool wait_for_epoch(uint64_t target, uint64_t lookahead) {
    while (!stopped()) {
      const auto now = io_.realtime_ns();
      if (now >= target || target - now <= lookahead) return true;
      const auto delay = std::min(target - now - lookahead,
                                  static_cast<uint64_t>(nanoseconds(kStopPollInterval).count()));
      io_.sleep_until(io_.now() + nanoseconds(delay));
    }
    return false;
  }

  bool wait_until(TimePoint deadline) {
    while (!stopped()) {
      const auto now = io_.now();
      if (now >= deadline) return true;
      io_.sleep_until(std::min(deadline, now + kStopPollInterval));
    }
    return false;
  }

  const PcapReplayOptions& options_;
  const ReplayIo& io_;
  PcapReplayResult& result_;
  std::optional<uint64_t> first_timestamp_;
  uint64_t last_timestamp_ = 0;
  uint64_t pass_epoch_ = 0;
  uint64_t last_hardware_target_ = 0;
  TimePoint pass_start_{};
  TimePoint next_rate_time_ = TimePoint::min();
};

}  // namespace

std::string validate_pcap_replay_options(const PcapReplayOptions& options) {
  if (options.capture_path.empty() || options.interface_name.empty()) {
    return "capture path and TX interface are required";
  }
  if (options.repetitions == 0 || (options.loop && options.repetitions != 1)) {
    return "repetitions must be positive and finite repetitions and looping are mutually exclusive";
  }
  switch (options.timing) {
    case PcapReplayTiming::AS_FAST_AS_POSSIBLE:
    case PcapReplayTiming::CAPTURE:
    case PcapReplayTiming::CAPTURE_HARDWARE:
    case PcapReplayTiming::FIXED_RATE:
      break;
    default:
      return "invalid replay timing mode";
  }
  if (options.timing == PcapReplayTiming::FIXED_RATE) {
    if (!std::isfinite(options.rate_mbps) || options.rate_mbps <= 0) {
      return "rate must be finite and positive";
    }
  } else if (options.rate_mbps != 0) {
    return "rate is only supported in rate timing mode";
  }
  const bool capture_timing = options.timing == PcapReplayTiming::CAPTURE ||
                              options.timing == PcapReplayTiming::CAPTURE_HARDWARE;
  if (capture_timing) {
    if (!std::isfinite(options.speed) || options.speed <= 0) {
      return "capture speed must be finite and positive";
    }
  } else if (options.speed != 1) {
    return "speed is only supported in capture timing mode";
  }
  if (options.use_capture_epoch &&
      (!capture_timing || options.loop || options.repetitions != 1 || options.speed != 1)) {
    return "capture epoch timing requires software or hardware capture timing and one pass at 1x";
  }
  return {};
}

PcapReplayResult run_pcap_replay(const PcapReplayOptions& options, size_t max_frame_bytes,
                                 size_t max_batch, const ReplayIo& io) {
  PcapReplayResult result;
  try {
    const auto frame_limit = std::min(kMaxIpv4Frame, max_frame_bytes);
    const auto batch_limit =
        options.timing == PcapReplayTiming::AS_FAST_AS_POSSIBLE ? max_batch : 1;
    ReplayFrames frames(batch_limit);
    PcapReader reader(options.capture_path);
    ReplayRun run(options, io, result);
    while ((options.loop || result.completed_passes < options.repetitions) && !run.stopped()) {
      run.start_pass();
      const auto before_pass = result.packets_submitted;
      size_t pending = 0;
      uint64_t bytes = 0;
      while (!run.stopped()) {
        auto record = reader.read(frames[pending], frame_limit);
        if (!record) break;
        if (!record->skip) record->skip = validate_and_rewrite(frames[pending], options.overrides);
        if (record->skip) {
          auto& skip = result.skips[static_cast<size_t>(*record->skip)];
          if (skip.records++ == 0) skip.first_record = reader.record_index();
          continue;
        }
        bytes += frames[pending++].size();
        if (pending == batch_limit) {
          if (!run.submit(frames, pending, bytes, record->timestamp_ns)) return result;
          pending = 0;
          bytes = 0;
        }
      }
      if (run.stopped() || (pending != 0 && !run.submit(frames, pending, bytes, 0))) return result;
      if (result.packets_submitted == before_pass) {
        throw ReplayError(Status::INVALID_PARAMETER,
                          options.capture_path + ": no replayable UDP packets");
      }
      ++result.completed_passes;
      if (options.loop || result.completed_passes < options.repetitions) reader.rewind();
    }
  } catch (const ReplayError& error) {
    result.status = error.status;
    result.error = error.what();
  }
  return result;
}

}  // namespace daqiri::detail
