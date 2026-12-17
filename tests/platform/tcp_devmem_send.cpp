// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "tcp_devmem_probe_common.h"

#include <algorithm>
#include <array>
#include <iostream>

namespace {

using namespace daqiri::test::tcp_devmem;

void send_stream(const sockaddr_in& address, uint64_t bytes, uint16_t source_port,
                 bool bandwidth) {
  Fd socket_fd(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), "sender socket");
  const int fd = socket_fd.get();
  const timeval timeout{kTimeoutMs / 1000, 0};
  if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0) {
    system_error("sender SO_SNDTIMEO");
  }
  if (source_port != 0) {
    sockaddr_in source{};
    source.sin_family = AF_INET;
    source.sin_port = htons(source_port);
    if (bind(fd, reinterpret_cast<const sockaddr*>(&source), sizeof(source)) != 0) {
      system_error("sender bind");
    }
  }
  if (connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
    system_error("sender connect");
  }
  std::array<uint8_t, kReadBytes> data{};
  if (bandwidth) {
    for (size_t index = 0; index < data.size(); ++index) {
      data[index] = stream_byte(index);
    }
  }
  uint64_t sent = 0;
  while (sent < bytes) {
    const size_t count = std::min<uint64_t>(bytes - sent, data.size());
    if (!bandwidth) {
      for (size_t index = 0; index < count; ++index) {
        data[index] = stream_byte(sent + index);
      }
    }
    ssize_t rc;
    do {
      rc = send(fd, data.data(), count, MSG_NOSIGNAL);
    } while (rc < 0 && errno == EINTR);
    if (rc < 0) {
      system_error("send");
    }
    if (rc == 0) {
      throw std::runtime_error("send made no progress");
    }
    sent += rc;
  }
  if (shutdown(fd, SHUT_WR) != 0) {
    system_error("sender shutdown");
  }
  std::cout << "sent_bytes=" << sent << '\n';
}

}  // namespace

int main(int argc, char** argv) {
  try {
    const bool bandwidth = argc > 1 && std::strcmp(argv[1], "--bandwidth") == 0;
    const int first = bandwidth ? 2 : 1;
    const int arguments = argc - first;
    if (arguments == 3 || arguments == 4) {
      const auto bytes = number(argv[first + 2], 1, UINT64_MAX, "send byte count");
      const auto source_port =
          arguments == 4 ? number(argv[first + 3], 1, UINT16_MAX, "source port") : 0;
      send_stream(endpoint(argv[first], argv[first + 1]), bytes, source_port, bandwidth);
      return 0;
    }
    std::cerr << "Usage: " << argv[0]
              << " [--bandwidth] RECEIVER_IPV4 PORT BYTES [SOURCE_PORT]\n";
    return argc == 2 && std::string(argv[1]) == "--help" ? 0 : 1;
  } catch (const std::exception& e) {
    std::cerr << "Device Memory TCP sender: " << e.what() << '\n';
    return 1;
  }
}
