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

#include "tcp_devmem_probe_common.h"

#include <algorithm>
#include <array>
#include <iostream>

namespace {

using namespace daqiri::test::tcp_devmem;

void send_stream(const sockaddr_in& address, uint64_t bytes, uint16_t source_port) {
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
  uint64_t sent = 0;
  while (sent < bytes) {
    const size_t count = std::min<uint64_t>(bytes - sent, data.size());
    for (size_t index = 0; index < count; ++index) {
      data[index] = stream_byte(sent + index);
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
    if (argc == 4 || argc == 5) {
      const auto bytes = number(argv[3], 1, UINT64_MAX, "send byte count");
      const auto source_port = argc == 5 ? number(argv[4], 1, UINT16_MAX, "source port") : 0;
      send_stream(endpoint(argv[1], argv[2]), bytes, source_port);
      return 0;
    }
    std::cerr << "Usage: " << argv[0]
              << " RECEIVER_IPV4 PORT BYTES [SOURCE_PORT]\n";
    return argc == 2 && std::string(argv[1]) == "--help" ? 0 : 1;
  } catch (const std::exception& e) {
    std::cerr << "Device Memory TCP sender: " << e.what() << '\n';
    return 1;
  }
}
