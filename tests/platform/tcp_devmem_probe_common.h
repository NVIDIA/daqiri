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

#include <arpa/inet.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <system_error>

namespace daqiri::test::tcp_devmem {

constexpr size_t kReadBytes = 256 * 1024;
constexpr int kTimeoutMs = 30'000;

[[noreturn]] inline void system_error(const char* operation) {
  throw std::system_error(errno, std::generic_category(), operation);
}

class Fd {
 public:
  Fd(int fd, const char* operation) : fd_(fd) {
    if (fd_ < 0) {
      system_error(operation);
    }
  }
  ~Fd() {
    close(fd_);
  }
  Fd(const Fd&) = delete;
  Fd& operator=(const Fd&) = delete;

  int get() const {
    return fd_;
  }

 private:
  int fd_;
};

inline uint64_t number(const char* arg, uint64_t min, uint64_t max, const char* name) {
  uint64_t result = 0;
  const char* end = arg + std::strlen(arg);
  const auto parsed = std::from_chars(arg, end, result);
  if (parsed.ec != std::errc{} || parsed.ptr != end || result < min || result > max) {
    throw std::runtime_error(std::string("invalid ") + name + ": " + arg);
  }
  return result;
}

inline sockaddr_in endpoint(const char* ip, const char* port) {
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(number(port, 1, UINT16_MAX, "port"));
  if (inet_pton(AF_INET, ip, &address.sin_addr) != 1) {
    throw std::runtime_error(std::string("invalid IPv4 address: ") + ip);
  }
  return address;
}

#if defined(__CUDACC__)
__host__ __device__
#endif
    inline uint8_t
    stream_byte(uint64_t offset) {
  uint64_t word = (offset >> 3) + 0x9e3779b97f4a7c15ULL;
  word = (word ^ (word >> 30)) * 0xbf58476d1ce4e5b9ULL;
  word = (word ^ (word >> 27)) * 0x94d049bb133111ebULL;
  word ^= word >> 31;
  return static_cast<uint8_t>(word >> ((offset & 7) * 8));
}

}  // namespace daqiri::test::tcp_devmem
