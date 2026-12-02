/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

#include <daqiri/daqiri.h>

namespace {

using daqiri::Status;
using namespace std::chrono_literals;

constexpr char kLoopback[] = "127.0.0.1";

void check(Status status, const char* operation) {
  if (status != Status::SUCCESS) {
    throw std::runtime_error(std::string(operation) + " failed with status " +
                             std::to_string(static_cast<int>(status)));
  }
}

void send_byte(uintptr_t conn_id, char value) {
  std::unique_ptr<daqiri::BurstParams, decltype(&daqiri::free_all_packets_and_burst_tx)> burst(
      daqiri::create_tx_burst_params(), daqiri::free_all_packets_and_burst_tx);
  daqiri::set_connection_id(burst.get(), conn_id);
  daqiri::set_num_packets(burst.get(), 1);
  check(daqiri::get_tx_packet_burst(burst.get()), "get_tx_packet_burst");
  *static_cast<char*>(daqiri::get_packet_ptr(burst.get(), 0)) = value;
  check(daqiri::set_packet_lengths(burst.get(), 0, {1}), "set_packet_lengths");
  // send_tx_burst takes ownership of the allocated socket TX burst.
  check(daqiri::send_tx_burst(burst.release()), "send_tx_burst");
}

void expect_byte(uintptr_t conn_id, char expected) {
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  while (std::chrono::steady_clock::now() < deadline) {
    daqiri::BurstParams* burst = nullptr;
    const auto status = daqiri::get_rx_burst(&burst, conn_id, false);
    if (status == Status::NULL_PTR) {
      std::this_thread::sleep_for(1ms);
      continue;
    }
    check(status, "get_rx_burst");
    const bool matches = daqiri::get_num_packets(burst) == 1 &&
                         daqiri::get_packet_length(burst, 0) == 1 &&
                         *static_cast<const char*>(daqiri::get_packet_ptr(burst, 0)) == expected;
    daqiri::free_all_packets_and_burst_rx(burst);
    if (!matches) {
      throw std::runtime_error("Received an unexpected payload");
    }
    return;
  }
  throw std::runtime_error("get_rx_burst timed out");
}

struct UdpPeer {
  int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  ~UdpPeer() {
    if (fd >= 0) {
      ::close(fd);
    }
  }
};

void run_udp() {
  // Pass an empty address for the profile's address and port 0 for a free port.
  uintptr_t receiver = 0;
  uint16_t port = 0;
  check(daqiri::socket_bind_udp("", 0, &receiver, &port), "socket_bind_udp");
  std::cout << "UDP bound to " << kLoopback << ':' << port << '\n';

  // A plain Linux socket sends the first datagram so DAQIRI learns its reply peer.
  UdpPeer peer;
  sockaddr_in destination{};
  destination.sin_family = AF_INET;
  destination.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  destination.sin_port = htons(port);
  if (peer.fd < 0 ||
      ::connect(peer.fd, reinterpret_cast<const sockaddr*>(&destination), sizeof(destination)) !=
          0 ||
      ::send(peer.fd, "u", 1, 0) != 1) {
    throw std::runtime_error("UDP peer could not send to DAQIRI");
  }
  expect_byte(receiver, 'u');
  send_byte(receiver, 'u');
  pollfd ready{peer.fd, POLLIN, 0};
  char reply = 0;
  if (::poll(&ready, 1, 2000) != 1 || ::recv(peer.fd, &reply, 1, MSG_DONTWAIT) != 1 ||
      reply != 'u') {
    throw std::runtime_error("UDP peer did not receive the expected DAQIRI reply");
  }

  check(daqiri::socket_close(receiver), "socket_close (UDP)");
  uintptr_t replacement = 0;
  uint16_t rebound_port = 0;
  check(daqiri::socket_bind_udp("", port, &replacement, &rebound_port), "socket_bind_udp (reuse)");
  if (rebound_port != port || replacement == receiver || ::send(peer.fd, "r", 1, 0) != 1) {
    throw std::runtime_error("UDP port reuse failed");
  }
  expect_byte(replacement, 'r');
  check(daqiri::socket_close(replacement), "socket_close (rebound UDP)");
  std::cout << "UDP exchange and rebind succeeded on port " << port << '\n';
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 2 || std::string(argv[1]) == "--help") {
    std::cout << "Usage: " << argv[0] << " <runtime UDP YAML>\n";
    return argc == 2 ? 0 : 1;
  }

  bool initialized = false;
  try {
    daqiri::NetworkConfig config;
    check(daqiri::parse_network_config_from_yaml_file(argv[1], config), "parse_network_config");
    if (config.ifs_.size() != 1 || config.common_.protocol != daqiri::SocketProtocol::UDP) {
      throw std::runtime_error("Use the runtime UDP example YAML");
    }
    const auto& profile = config.ifs_.front().socket_;
    if (profile.mode_ != daqiri::SocketMode::DEFERRED || profile.local_ip_ != kLoopback ||
        !profile.remote_ip_.empty() || profile.remote_port_ != 0) {
      throw std::runtime_error("The example requires a deferred loopback profile without a peer");
    }
    check(daqiri::daqiri_init(config), "daqiri_init");
    initialized = true;
    run_udp();
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    if (initialized) {
      daqiri::shutdown();
    }
    return 1;
  }
  daqiri::shutdown();
  return 0;
}
