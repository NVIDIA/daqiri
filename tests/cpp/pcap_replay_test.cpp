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

#include "src/pcap_replay_internal.h"

#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {

using namespace std::chrono;
using daqiri::PcapReplayOptions;
using daqiri::PcapReplaySkipReason;
using daqiri::PcapReplayTiming;
using daqiri::Status;
using daqiri::detail::ReplayClock;
using daqiri::detail::ReplayFrames;
using Bytes = std::vector<uint8_t>;

#define CHECK(condition)                                                                    \
  do {                                                                                      \
    if (!(condition)) throw std::runtime_error(std::to_string(__LINE__) + ": " #condition); \
  } while (false)

void append_int(Bytes& bytes, uint32_t value, int width, bool little) {
  for (int index = 0; index < width; ++index) {
    const int shift = (little ? index : width - 1 - index) * 8;
    bytes.push_back(static_cast<uint8_t>(value >> shift));
  }
}

struct Capture {
  explicit Capture(bool little = true, bool nano = false, uint32_t linktype = 1,
                   uint32_t snaplen = 262144)
      : little(little) {
    append_int(bytes, nano ? 0xa1b23c4d : 0xa1b2c3d4, 4, little);
    append_int(bytes, 2, 2, little);
    append_int(bytes, 4, 2, little);
    append_int(bytes, 0, 4, little);
    append_int(bytes, 0, 4, little);
    append_int(bytes, snaplen, 4, little);
    append_int(bytes, linktype, 4, little);
  }

  void add(const Bytes& frame, uint32_t fraction = 0, uint32_t original_length = 0) {
    append_int(bytes, 1600000000, 4, little);
    append_int(bytes, fraction, 4, little);
    append_int(bytes, frame.size(), 4, little);
    append_int(bytes, original_length == 0 ? frame.size() : original_length, 4, little);
    bytes.insert(bytes.end(), frame.begin(), frame.end());
  }

  bool little;
  Bytes bytes;
};

class TempCapture {
 public:
  explicit TempCapture(const Bytes& bytes)
      : path_((std::filesystem::temp_directory_path() / "daqiri-replay-XXXXXX").string()) {
    const int fd = mkstemp(path_.data());
    CHECK(fd >= 0);
    close(fd);
    std::ofstream output(path_, std::ios::binary);
    output.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    output.close();
    if (!output) {
      unlink(path_.c_str());
      throw std::runtime_error("could not write test capture");
    }
  }
  ~TempCapture() {
    unlink(path_.c_str());
  }
  const std::string& path() const {
    return path_;
  }

 private:
  std::string path_;
};

Bytes frame(size_t payload_size, uint8_t fill) {
  Bytes packet(std::max<size_t>(60, 42 + payload_size), 0);
  packet[0] = 2;
  packet[6] = 2;
  packet[11] = 1;
  packet[12] = 8;
  packet[14] = 0x45;
  packet[17] = 28 + payload_size;
  packet[20] = 0x40;  // Don't Fragment
  packet[22] = 64;
  packet[23] = 17;
  packet[26] = 10;
  packet[30] = 10;
  packet[33] = 1;
  packet[34] = 0x10;
  packet[36] = 0x10;
  packet[39] = 8 + payload_size;
  std::fill_n(packet.begin() + 42, payload_size, fill);
  std::fill(packet.begin() + 42 + payload_size, packet.end(), 0xa5);
  return packet;
}

struct FakeReplay {
  ReplayClock::time_point now{};
  ReplayFrames sent;
  std::vector<ReplayClock::duration> times;
  std::vector<size_t> batches;
  uint64_t epoch_start = 1599999999ULL * 1000000000;
  std::vector<uint64_t> tx_targets;
  std::function<Status(const ReplayFrames&, size_t)> on_attempt;

  daqiri::PcapReplayResult run(const Capture& capture, PcapReplayOptions options = {},
                               size_t frame_limit = 2048, size_t batch_size = 2) {
    const TempCapture file(capture.bytes);
    options.capture_path = file.path();
    options.interface_name = "test";
    return daqiri::detail::run_pcap_replay(
        options, frame_limit, batch_size,
        {
            [&] { return now; },
            [&](auto deadline) { now = deadline; },
            [&](const auto& frames, size_t count, uint64_t target) {
              const auto status = on_attempt ? on_attempt(frames, count) : Status::SUCCESS;
              if (status == Status::SUCCESS) {
                sent.insert(sent.end(), frames.begin(), frames.begin() + count);
                times.push_back(now.time_since_epoch());
                batches.push_back(count);
                tx_targets.push_back(target);
              }
              return status;
            },
            [&] {
              return epoch_start + duration_cast<nanoseconds>(now.time_since_epoch()).count();
            },
        });
  }
};

void test_capture_formats() {
  const auto first = frame(3, 0x10);
  const auto second = frame(31, 0x20);
  const auto third = frame(0, 0);
  for (bool little : {false, true}) {
    for (bool nano : {false, true}) {
      Capture capture(little, nano);
      capture.add(first, 11);
      capture.add(second, 12);
      capture.add(third, 13);
      FakeReplay fast;
      const auto result = fast.run(capture);
      CHECK(result.status == Status::SUCCESS);
      CHECK(result.completed_passes == 1);
      CHECK(result.packets_submitted == 3);
      CHECK(result.bytes_submitted == first.size() + second.size() + third.size());
      CHECK((fast.sent == ReplayFrames{first, second, third}));
      CHECK((fast.batches == std::vector<size_t>{2, 1}));

      FakeReplay timed;
      PcapReplayOptions options;
      options.timing = PcapReplayTiming::CAPTURE;
      CHECK(timed.run(capture, options).status == Status::SUCCESS);
      CHECK(timed.times[1] - timed.times[0] == (nano ? nanoseconds(1) : microseconds(1)));
    }
  }
}

uint32_t checksum_residue(const Bytes& bytes) {
  uint32_t sum = 0;
  for (size_t index = 0; index < bytes.size(); ++index) {
    sum += static_cast<uint32_t>(bytes[index]) << (index % 2 == 0 ? 8 : 0);
    sum = (sum & 0xffff) + (sum >> 16);
  }
  return sum;
}

void test_overrides() {
  const auto original = frame(3, 0x44);
  Capture capture;
  capture.add(original);
  PcapReplayOptions options;
  options.overrides.dst_mac = {{2, 1, 2, 3, 4, 5}};
  options.overrides.src_mac = {{2, 7, 8, 9, 10, 11}};
  options.overrides.src_ip = {{198, 51, 100, 1}};
  options.overrides.dst_ip = {{192, 0, 2, 44}};
  options.overrides.src_port = 32000;
  options.overrides.dst_port = 31000;
  FakeReplay replay;
  CHECK(replay.run(capture, options).status == Status::SUCCESS);
  const auto& packet = replay.sent.front();
  CHECK(packet.size() == original.size());
  CHECK(std::equal(packet.begin() + 42, packet.end(), original.begin() + 42));
  CHECK(
      (Bytes(packet.begin(), packet.begin() + 12) == Bytes{2, 1, 2, 3, 4, 5, 2, 7, 8, 9, 10, 11}));
  CHECK((Bytes(packet.begin() + 26, packet.begin() + 38) ==
         Bytes{198, 51, 100, 1, 192, 0, 2, 44, 0x7d, 0, 0x79, 0x18}));
  CHECK(checksum_residue(Bytes(packet.begin() + 14, packet.begin() + 34)) == 0xffff);
  Bytes udp_pseudo_header(packet.begin() + 26, packet.begin() + 34);
  udp_pseudo_header.insert(udp_pseudo_header.end(), {0, 17, 0, 11});
  udp_pseudo_header.insert(udp_pseudo_header.end(), packet.begin() + 34, packet.begin() + 45);
  CHECK(checksum_residue(udp_pseudo_header) == 0xffff);
}

void test_skips_and_errors() {
  const auto valid = frame(3, 0x44);
  Capture capture;
  capture.add(Bytes(valid.begin(), valid.begin() + 40), 0, valid.size());
  auto invalid = valid;
  invalid[12] = 0x81;  // VLAN
  capture.add(invalid);
  invalid = valid;
  invalid[14] = 0x46;
  capture.add(invalid);
  invalid = valid;
  invalid[20] = 0x20;
  capture.add(invalid);
  invalid = valid;
  invalid[23] = 6;
  capture.add(invalid);
  invalid = valid;
  invalid[39] = 2;
  capture.add(invalid);
  capture.add(frame(30, 0));
  capture.add(valid);
  const auto result = FakeReplay{}.run(capture, {}, 60);
  CHECK(result.status == Status::SUCCESS);
  CHECK(result.packets_submitted == 1);
  for (size_t index = 0; index < result.skips.size(); ++index) {
    CHECK(result.skips[index].records == 1);
    CHECK(result.skips[index].first_record == index + 1);
  }

  capture.bytes.pop_back();
  const auto truncated = FakeReplay{}.run(capture);
  CHECK(truncated.error.find("record 8: incomplete or unreadable record body") !=
        std::string::npos);
  Capture partial_header;
  partial_header.add(valid);
  partial_header.bytes.push_back(0);
  const auto partial = FakeReplay{}.run(partial_header, {}, 2048, 1);
  CHECK(partial.packets_submitted == 1);
  CHECK(partial.error.find("record 2: incomplete or unreadable record header") !=
        std::string::npos);
  Capture bad_linktype(true, false, 113);
  CHECK(FakeReplay{}.run(bad_linktype).status == Status::NOT_SUPPORTED);
  Capture pcapng;
  std::copy_n(Bytes{0x0a, 0x0d, 0x0d, 0x0a}.begin(), 4, pcapng.bytes.begin());
  CHECK(FakeReplay{}.run(pcapng).error.find("PCAPNG") != std::string::npos);
  Capture bad_time;
  bad_time.add(valid, 1000000);
  CHECK(FakeReplay{}.run(bad_time).error.find("fractional timestamp") != std::string::npos);
  Capture bad_lengths(true, false, 1, 40);
  bad_lengths.add(valid);
  CHECK(FakeReplay{}.run(bad_lengths).error.find("invalid captured length") != std::string::npos);
  Capture skipped;
  skipped.add(invalid);
  PcapReplayOptions loop;
  loop.loop = true;
  CHECK(FakeReplay{}.run(skipped, loop).error.find("no replayable UDP packets") !=
        std::string::npos);
}

void test_pacing() {
  Capture capture;
  capture.add(frame(1, 1), 10000);
  capture.add(frame(33, 2), 50000);
  capture.add(frame(2, 3), 30000);
  capture.add(frame(1, 4), 110000);
  PcapReplayOptions options;
  options.timing = PcapReplayTiming::CAPTURE;
  options.speed = 2;
  options.repetitions = 2;
  FakeReplay replay;
  const auto result = replay.run(capture, options);
  CHECK(result.status == Status::SUCCESS);
  CHECK(result.completed_passes == 2);
  CHECK((replay.times ==
         std::vector<ReplayClock::duration>{0ms, 20ms, 20ms, 50ms, 50ms, 70ms, 70ms, 100ms}));
  CHECK(replay.sent[1] == frame(33, 2));
  CHECK(replay.sent[2] == frame(2, 3));

  FakeReplay delayed;
  delayed.on_attempt = [&](const auto&, size_t) {
    return delayed.now.time_since_epoch() < 1ms ? Status::NO_SPACE_AVAILABLE : Status::SUCCESS;
  };
  const auto delayed_result = delayed.run(capture, options);
  CHECK(delayed_result.status == Status::SUCCESS);
  CHECK(delayed.times[0] == 1ms);
  CHECK(delayed.times[1] - delayed.times[0] == 20ms);

  options.timing = PcapReplayTiming::FIXED_RATE;
  options.speed = 1;
  options.rate_mbps = 1;
  FakeReplay rate;
  CHECK(rate.run(capture, options).packets_submitted == 8);
  CHECK(rate.times[1] == 480us);
  CHECK(rate.times[2] == 1080us);
  CHECK(rate.times[4] == 2040us);
}

void test_backpressure_and_stop() {
  Capture capture;
  const auto first = frame(1, 1);
  const auto second = frame(2, 2);
  capture.add(first);
  capture.add(second, 100000);
  FakeReplay replay;
  int attempts = 0;
  replay.on_attempt = [&](const auto& frames, size_t count) {
    CHECK(count == 2);
    CHECK(frames[0] == first && frames[1] == second);
    ++attempts;
    if (attempts == 1) return Status::NO_FREE_PACKET_BUFFERS;
    if (attempts == 2) return Status::NO_SPACE_AVAILABLE;
    return Status::SUCCESS;
  };
  const auto retried = replay.run(capture);
  CHECK(retried.status == Status::SUCCESS);
  CHECK(retried.tx_retries == 2);
  CHECK(retried.tx_failed_packets == 0);
  CHECK((replay.sent == ReplayFrames{first, second}));

  FakeReplay stalled;
  stalled.on_attempt = [](const auto&, size_t) { return Status::NO_FREE_BURST_BUFFERS; };
  const auto timeout = stalled.run(capture);
  CHECK(timeout.status == Status::NOT_READY);
  CHECK(timeout.tx_failed_packets == 2);
  CHECK(stalled.now.time_since_epoch() == 5s);
  CHECK(timeout.packets_submitted == 0);

  FakeReplay fatal;
  fatal.on_attempt = [](const auto&, size_t) { return Status::INTERNAL_ERROR; };
  CHECK(fatal.run(capture).tx_failed_packets == 2);

  FakeReplay stopped;
  PcapReplayOptions options;
  options.timing = PcapReplayTiming::CAPTURE;
  options.loop = true;
  options.stop_requested = [&] { return stopped.now.time_since_epoch() >= 25ms; };
  const auto stopped_result = stopped.run(capture, options);
  CHECK(stopped_result.status == Status::SUCCESS);
  CHECK(stopped_result.cancelled && stopped_result.packets_submitted == 1);
  CHECK(stopped_result.completed_passes == 0);

  FakeReplay looping;
  options.timing = PcapReplayTiming::AS_FAST_AS_POSSIBLE;
  options.stop_requested = [&] { return looping.sent.size() >= 5; };
  const auto loop_result = looping.run(capture, options, 2048, 1);
  CHECK(loop_result.cancelled && loop_result.packets_submitted == 5);
  CHECK(loop_result.completed_passes == 2);
  CHECK((looping.sent == ReplayFrames{first, second, first, second, first}));
}

void test_hardware_and_epoch_timing() {
  using daqiri::detail::validate_pcap_replay_options;
  Capture capture;
  capture.add(frame(1, 1), 10000);
  capture.add(frame(2, 2), 510000);
  capture.add(frame(3, 3), 500000);
  PcapReplayOptions options;
  options.timing = PcapReplayTiming::CAPTURE_HARDWARE;
  options.speed = 0.1;
  options.repetitions = 2;
  FakeReplay hardware;
  const auto scheduled = hardware.run(capture, options);
  CHECK(scheduled.status == Status::SUCCESS);
  CHECK(scheduled.completed_passes == 2 && scheduled.packets_submitted == 6);
  CHECK(hardware.tx_targets[0] == hardware.epoch_start + 100000000);
  constexpr uint64_t scaled_gap = 5000000000ULL;
  CHECK(hardware.tx_targets[1] - hardware.tx_targets[0] == scaled_gap);
  CHECK(hardware.times[0] == 0ms && hardware.times[1] == 5s);
  CHECK(hardware.tx_targets[2] == hardware.tx_targets[1]);
  CHECK(hardware.tx_targets[3] >= hardware.tx_targets[2]);
  for (size_t index = 0; index < hardware.times.size(); ++index) {
    const auto submitted =
        hardware.epoch_start + duration_cast<nanoseconds>(hardware.times[index]).count();
    CHECK(hardware.tx_targets[index] - submitted == 100000000);
  }

  FakeReplay stalled;
  stalled.on_attempt = [](const auto&, size_t) { return Status::NO_SPACE_AVAILABLE; };
  const auto missed = stalled.run(capture, options);
  CHECK(missed.status == Status::NOT_READY && missed.tx_failed_packets == 1);
  CHECK(missed.error.find("missed hardware replay deadline") != std::string::npos);
  CHECK(stalled.now.time_since_epoch() == 100ms);

  FakeReplay unsupported;
  unsupported.on_attempt = [](const auto&, size_t) { return Status::NOT_SUPPORTED; };
  const auto rejected = unsupported.run(capture, options);
  CHECK(rejected.status == Status::NOT_SUPPORTED && rejected.tx_failed_packets == 1);
  CHECK(rejected.error.find("hardware packet scheduling") != std::string::npos);

  options.use_capture_epoch = true;
  options.capture_path = "test.pcap";
  options.interface_name = "port";
  CHECK(!validate_pcap_replay_options(options).empty());
  options.speed = 1;
  options.repetitions = 1;
  CHECK(validate_pcap_replay_options(options).empty());
  FakeReplay absolute;
  const auto unordered = absolute.run(capture, options);
  CHECK(unordered.status == Status::INVALID_PARAMETER && unordered.packets_submitted == 2);
  CHECK(unordered.error.find("must be in order") != std::string::npos);
  CHECK(absolute.tx_targets[0] == 1600000000010000000ULL);
  CHECK(absolute.times[0] == 910ms);

  FakeReplay past;
  past.epoch_start += 2000000000;
  const auto old_capture = past.run(capture, options);
  CHECK(old_capture.status == Status::INVALID_PARAMETER && old_capture.packets_submitted == 0);
  CHECK(old_capture.error.find("in the past") != std::string::npos);

  FakeReplay software;
  options.timing = PcapReplayTiming::CAPTURE;
  CHECK(software.run(capture, options).packets_submitted == 2);
  CHECK(software.times[0] == 1010ms);
  CHECK(software.tx_targets[0] == 0);
}

}  // namespace

int main() {
  try {
    test_capture_formats();
    test_overrides();
    test_skips_and_errors();
    test_pacing();
    test_backpressure_and_stop();
    test_hardware_and_epoch_timing();
  } catch (const std::exception& error) {
    std::cerr << "PCAP replay test failed at " << error.what() << '\n';
    return 1;
  }
  return 0;
}
