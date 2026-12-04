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

#include <arpa/inet.h>

#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string_view>
#include <unordered_set>

#include <daqiri/daqiri.h>
#include <daqiri/pcap_replay.h>

#include "src/pcap_replay_internal.h"

namespace {

using daqiri::PcapReplayTiming;
using daqiri::Status;

volatile std::sig_atomic_t stop_requested = 0;

void stop_handler(int) {
  stop_requested = 1;
}

void print_usage(std::ostream& out) {
  out << "Usage: daqiri_pcap_replay <config.yaml> <capture.pcap> --interface NAME [options]\n"
      << "  --queue ID             TX queue (default 0)\n"
      << "  --repeat N | --loop    Total passes (default 1) or run until stopped\n"
      << "  --rate-mbps RATE       Cap the Ethernet frame byte rate (megabits/s)\n"
      << "  --timing software     Follow capture timing with host sleeps (alias: capture)\n"
      << "  --timing hardware     Schedule packets from capture timing on the NIC\n"
      << "                        Default is maximum throughput\n"
      << "  --speed MULTIPLIER     Capture timing multiplier (default 1)\n"
      << "  --capture-epoch       Use original future timestamps, one pass at 1x\n"
      << "  --src-mac MAC          Override the source Ethernet address\n"
      << "  --dst-mac MAC          Override the destination Ethernet address\n"
      << "  --src-ip IPV4          Override the source IPv4 address\n"
      << "  --dst-ip IPV4          Override the destination IPv4 address\n"
      << "  --src-port PORT        Override the source UDP port\n"
      << "  --dst-port PORT        Override the destination UDP port\n";
}

template <typename Integer>
Integer parse_integer(std::string_view text, std::string_view option, int base = 10) {
  Integer value{};
  const auto end = text.data() + text.size();
  const auto parsed = std::from_chars(text.data(), end, value, base);
  if (parsed.ec != std::errc() || parsed.ptr != end) {
    throw std::invalid_argument("invalid value for " + std::string(option) + ": " +
                                std::string(text));
  }
  return value;
}

double parse_real(const char* text, std::string_view option) {
  char* end = nullptr;
  errno = 0;
  const auto value = std::strtod(text, &end);
  if (errno == ERANGE || end == text || *end != '\0') {
    throw std::invalid_argument("invalid value for " + std::string(option) + ": " + text);
  }
  return value;
}

std::array<uint8_t, 6> parse_mac(std::string_view text, std::string_view option) {
  if (text.size() != 17 || text[2] != ':' || text[5] != ':' || text[8] != ':' || text[11] != ':' ||
      text[14] != ':') {
    throw std::invalid_argument("expected six colon-separated MAC octets for " +
                                std::string(option));
  }
  std::array<uint8_t, 6> address{};
  for (size_t index = 0; index < address.size(); ++index) {
    address[index] = parse_integer<uint8_t>(text.substr(index * 3, 2), option, 16);
  }
  return address;
}

std::array<uint8_t, 4> parse_ipv4(const char* text, std::string_view option) {
  std::array<uint8_t, 4> address{};
  if (inet_pton(AF_INET, text, address.data()) != 1) {
    throw std::invalid_argument("invalid IPv4 address for " + std::string(option) + ": " + text);
  }
  return address;
}

daqiri::PcapReplayOptions parse_options(int argc, char** argv) {
  if (argc < 3) throw std::invalid_argument("config and capture paths are required");
  daqiri::PcapReplayOptions options;
  options.capture_path = argv[2];
  options.stop_requested = [] { return stop_requested != 0; };
  std::unordered_set<std::string_view> supplied;
  for (int arg = 3; arg < argc; ++arg) {
    const std::string_view flag(argv[arg]);
    if (!supplied.insert(flag).second) {
      throw std::invalid_argument("duplicate option " + std::string(flag));
    }
    if (flag == "--loop") {
      options.loop = true;
      continue;
    }
    if (flag == "--capture-epoch") {
      options.use_capture_epoch = true;
      continue;
    }
    if (++arg == argc || std::string_view(argv[arg]).substr(0, 2) == "--") {
      throw std::invalid_argument("missing value for " + std::string(flag));
    }
    const char* value = argv[arg];
    if (flag == "--interface")
      options.interface_name = value;
    else if (flag == "--queue")
      options.queue_id = parse_integer<uint16_t>(value, flag);
    else if (flag == "--repeat")
      options.repetitions = parse_integer<uint64_t>(value, flag);
    else if (flag == "--rate-mbps") {
      options.rate_mbps = parse_real(value, flag);
      options.timing = PcapReplayTiming::FIXED_RATE;
    } else if (flag == "--timing") {
      const std::string_view mode(value);
      if (mode == "software" || mode == "capture") {
        options.timing = PcapReplayTiming::CAPTURE;
      } else if (mode == "hardware") {
        options.timing = PcapReplayTiming::CAPTURE_HARDWARE;
      } else {
        throw std::invalid_argument("--timing accepts software or hardware");
      }
    } else if (flag == "--speed")
      options.speed = parse_real(value, flag);
    else if (flag == "--src-mac")
      options.overrides.src_mac = parse_mac(value, flag);
    else if (flag == "--dst-mac")
      options.overrides.dst_mac = parse_mac(value, flag);
    else if (flag == "--src-ip")
      options.overrides.src_ip = parse_ipv4(value, flag);
    else if (flag == "--dst-ip")
      options.overrides.dst_ip = parse_ipv4(value, flag);
    else if (flag == "--src-port")
      options.overrides.src_port = parse_integer<uint16_t>(value, flag);
    else if (flag == "--dst-port")
      options.overrides.dst_port = parse_integer<uint16_t>(value, flag);
    else
      throw std::invalid_argument("unknown option " + std::string(flag));
  }
  if (options.loop && supplied.count("--repeat")) {
    throw std::invalid_argument("--loop and --repeat are mutually exclusive");
  }
  if (supplied.count("--rate-mbps") && supplied.count("--timing")) {
    throw std::invalid_argument("--rate-mbps and --timing are mutually exclusive");
  }
  if (supplied.count("--speed") && !supplied.count("--timing")) {
    throw std::invalid_argument("--speed requires software or hardware capture timing");
  }
  const auto error = daqiri::detail::validate_pcap_replay_options(options);
  if (!error.empty()) throw std::invalid_argument(error);
  return options;
}

void print_result(const daqiri::PcapReplayResult& result, Status drain) {
  constexpr const char* skip_names[] = {
      "incomplete capture (captured length smaller than original length)",
      "unsupported EtherType (only untagged IPv4 is supported)",
      "IPv4 options",
      "fragmented IPv4",
      "non-UDP IPv4",
      "malformed or incomplete Ethernet/IPv4/UDP packet",
      "frame exceeds the TX buffer or IPv4 frame limit",
  };
  static_assert(std::size(skip_names) == static_cast<size_t>(daqiri::PcapReplaySkipReason::COUNT));
  uint64_t skipped = 0;
  for (size_t index = 0; index < result.skips.size(); ++index) {
    const auto& skip = result.skips[index];
    skipped += skip.records;
    if (skip.records != 0) {
      std::cerr << "Skipped " << skip.records << " record(s): " << skip_names[index]
                << " (first at record " << skip.first_record << ")\n";
    }
  }
  if (result.status != Status::SUCCESS) std::cerr << "Replay error: " << result.error << '\n';
  std::cout << "Submitted " << result.packets_submitted << " packets, " << result.bytes_submitted
            << " Ethernet frame bytes in " << result.completed_passes << " complete pass(es); "
            << skipped << " skipped records, " << result.tx_retries << " TX retries, "
            << result.tx_failed_packets << " TX failed packets"
            << (result.cancelled ? " (stopped)" : "") << '\n';
  if (drain == Status::SUCCESS) {
    std::cout << "TX drain complete\n";
  } else {
    std::cerr << "TX drain failed (status " << static_cast<int>(drain) << ")\n";
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc == 2 && (std::string_view(argv[1]) == "--help" || std::string_view(argv[1]) == "-h")) {
    print_usage(std::cout);
    return 0;
  }

  daqiri::PcapReplayOptions options;
  try {
    options = parse_options(argc, argv);
  } catch (const std::invalid_argument& error) {
    std::cerr << error.what() << '\n';
    print_usage(std::cerr);
    return 2;
  }
  daqiri::NetworkConfig config{};
  if (daqiri::parse_network_config_from_yaml_file(argv[1], config) != Status::SUCCESS) {
    std::cerr << "Could not read DAQIRI configuration from " << argv[1] << '\n';
    return 1;
  }
  if (config.common_.engine_type != daqiri::EngineType::IBVERBS) {
    std::cerr << "PCAP replay requires a raw ibverbs TX configuration\n";
    return 1;
  }
  std::signal(SIGINT, stop_handler);
  std::signal(SIGTERM, stop_handler);
  if (daqiri::daqiri_init(config) != Status::SUCCESS) {
    std::cerr << "Could not initialize DAQIRI from " << argv[1] << '\n';
    return 1;
  }

  daqiri::PcapReplayResult result;
  try {
    result = daqiri::replay_pcap(options);
  } catch (const std::exception& error) {
    result.status = Status::GENERIC_FAILURE;
    result.error = error.what();
  }
  const auto drain = daqiri::wait_for_tx_idle(5000);
  daqiri::shutdown();
  print_result(result, drain);
  return result.status == Status::SUCCESS && drain == Status::SUCCESS ? 0 : 1;
}
