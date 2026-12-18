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

#include <daqiri/daqiri.h>
#include "tcp_devmem_probe_common.h"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <memory>
#include <thread>
#include <vector>

namespace {

using namespace daqiri;
using namespace std::chrono_literals;
using daqiri::test::tcp_devmem::number;
using daqiri::test::tcp_devmem::stream_byte;

using Burst = std::unique_ptr<BurstParams, decltype(&free_all_packets_and_burst_rx)>;

struct Shutdown {
  ~Shutdown() {
    daqiri::shutdown();
  }
};

void require(Status actual, Status expected, const char* operation) {
  if (actual != expected) {
    throw std::runtime_error(std::string(operation) + " returned " +
                             std::to_string(static_cast<int>(actual)));
  }
}

template <typename Get>
void wait_for(Get get, Status idle, Status expected, const char* operation) {
  const auto deadline = std::chrono::steady_clock::now() + 30s;
  auto status = get();
  while (status == idle && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
    status = get();
  }
  require(status, expected, operation);
}

void require_device_pointer(const void* pointer) {
  cudaPointerAttributes attributes{};
  if (cudaPointerGetAttributes(&attributes, pointer) != cudaSuccess ||
      attributes.type != cudaMemoryTypeDevice) {
    throw std::runtime_error("DAQIRI did not return a device pointer");
  }
}

void verify(const void* pointer, size_t length, uint64_t offset, std::vector<uint8_t>& scratch,
            bool device) {
  auto* data = static_cast<const uint8_t*>(pointer);
  if (device) {
    require_device_pointer(pointer);
    scratch.resize(length);
    if (cudaMemcpy(scratch.data(), pointer, length, cudaMemcpyDeviceToHost) != cudaSuccess) {
      throw std::runtime_error("Could not read DAQIRI device data");
    }
    data = scratch.data();
  }
  for (size_t i = 0; i < length; ++i) {
    if (data[i] != stream_byte(offset + i)) {
      throw std::runtime_error("Unexpected byte at TCP stream offset " +
                               std::to_string(offset + i));
    }
  }
}

void test_receiver(const char* yaml, const char* address, uint16_t port, uint64_t bytes,
                   bool deferred, bool device) {
  require(daqiri_init_from_yaml_file(yaml), Status::SUCCESS, "DAQIRI init");
  const Shutdown shutdown;
  uintptr_t listener = 0;
  uintptr_t conn = 0;
  if (deferred) {
    uint16_t bound = 0;
    require(socket_listen_tcp(address, port, &listener, &bound), Status::SUCCESS, "TCP listen");
    if (bound != port) {
      throw std::runtime_error("unexpected local port");
    }
  }
  std::cout << "READY" << std::endl;
  if (deferred) {
    wait_for([&] { return socket_accept_tcp(listener, &conn); }, Status::NOT_READY, Status::SUCCESS,
             "TCP accept");
  } else {
    const auto deadline = std::chrono::steady_clock::now() + 30s;
    auto status = socket_get_server_conn_id(address, port, &conn);
    while (status != Status::SUCCESS && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(1ms);
      status = socket_get_server_conn_id(address, port, &conn);
    }
    require(status, Status::SUCCESS, "configured TCP connection");
  }

  Burst retained(nullptr, &free_all_packets_and_burst_rx);
  std::vector<uint8_t> scratch;
  uint64_t received = 0;
  uint64_t fragments = 0;
  while (received < bytes) {
    BurstParams* raw = nullptr;
    wait_for([&] { return get_rx_burst(&raw, conn, false); }, Status::NULL_PTR, Status::SUCCESS,
             "TCP device RX burst");
    Burst burst(raw, &free_all_packets_and_burst_rx);
    for (int i = 0; i < static_cast<int>(get_num_packets(raw)); ++i) {
      const auto length = get_packet_length(raw, i);
      if (length == 0 || length > bytes - received || get_connection_id(raw) != conn) {
        throw std::runtime_error("Invalid DAQIRI burst metadata");
      }
      verify(get_packet_ptr(raw, i), length, received, scratch, device);
      received += length;
      ++fragments;
    }
    if (!retained) {
      retained = std::move(burst);
    } else {
      // Exercise partial and whole-burst token release on the same burst.
      free_packet(raw, 0);
      free_packet(raw, 0);
    }
  }
  if (deferred) {
    BurstParams* extra = nullptr;
    wait_for([&] { return get_rx_burst(&extra, conn, false); }, Status::NULL_PTR,
             Status::END_OF_STREAM, "TCP device RX EOF");
    require(socket_close(conn), Status::SUCCESS, "TCP close");
    require(socket_close(listener), Status::SUCCESS, "TCP listener close");
  }
  verify(get_packet_ptr(retained.get(), 0), get_packet_length(retained.get(), 0), 0, scratch,
         device);
  std::cout << (device ? "verified_device_bytes=" : "verified_host_bytes=") << received
            << " fragments=" << fragments << '\n';
}

void test_sender(const char* yaml, const char* address, uint16_t port, uint64_t bytes,
                 bool deferred, const char* local_addr, uint16_t local_port) {
  require(daqiri_init_from_yaml_file(yaml), Status::SUCCESS, "DAQIRI init");
  const Shutdown shutdown;
  uintptr_t conn = 0;
  if (deferred) {
    uint16_t bound = 0;
    require(socket_connect_tcp(address, port, local_addr, local_port, &conn, &bound),
            Status::SUCCESS, "TCP connect");
    if (local_port && bound != local_port) {
      throw std::runtime_error("unexpected TCP source port");
    }
  }

  using TxBurst = std::unique_ptr<BurstParams, decltype(&free_all_packets_and_burst_tx)>;
  auto make_burst = [conn](size_t count) {
    TxBurst burst(create_tx_burst_params(), &free_all_packets_and_burst_tx);
    set_header(burst.get(), 0, 0, count, 1);
    set_connection_id(burst.get(), conn);
    return burst;
  };
  constexpr size_t kBuffers = 32;
  constexpr size_t kBufferSize = 65536;
  constexpr size_t kChunk = kBufferSize - 13;
  {
    auto held = make_burst(kBuffers);
    require(get_tx_packet_burst(held.get()), Status::SUCCESS, "reserve GPU TX pool");
    auto extra = make_burst(1);
    require(get_tx_packet_burst(extra.get()), Status::NO_FREE_BURST_BUFFERS, "GPU TX exhaustion");
    free_packet(held.get(), 0);
    free_packet(held.get(), 0);
    require(get_tx_packet_burst(extra.get()), Status::SUCCESS, "reuse released GPU TX buffer");
    require(set_packet_lengths(extra.get(), 0, {kBufferSize + 1}), Status::INVALID_PARAMETER,
            "reject out-of-bounds length");
  }

  std::vector<uint8_t> payload(kChunk);
  uint64_t sent = 0;
  uint64_t submitted_bursts = 0;
  while (sent < bytes) {
    const size_t count = std::min<uint64_t>(kBuffers, (bytes - sent - 1) / kChunk + 1);
    auto burst = make_burst(count);
    require(get_tx_packet_burst(burst.get()), Status::SUCCESS, "allocate GPU TX burst");
    for (size_t i = 0; i < count; ++i) {
      const auto length = std::min<uint64_t>(kChunk, bytes - sent);
      for (size_t j = 0; j < length; ++j) {
        payload[j] = stream_byte(sent + j);
      }
      auto* pointer = get_packet_ptr(burst.get(), i);
      require_device_pointer(pointer);
      if (i == 0) {
        require(set_udp_payload(burst.get(), i, payload.data(), length), Status::SUCCESS,
                "copy payload through the socket API");
      } else if (cudaMemcpy(pointer, payload.data(), length, cudaMemcpyHostToDevice) !=
                 cudaSuccess) {
        throw std::runtime_error("Could not fill GPU TX data");
      }
      require(set_packet_lengths(burst.get(), i, {static_cast<int>(length)}), Status::SUCCESS,
              "set GPU TX length");
      sent += length;
    }
    require(send_tx_burst(burst.release()), Status::SUCCESS, "submit GPU TX burst");
    ++submitted_bursts;
  }
  if (deferred) {
    require(socket_close(conn), Status::SUCCESS, "TCP close");
  }
  std::cout << "completed_device_tx_bytes=" << sent << " bursts=" << submitted_bursts << '\n';
}

}  // namespace

int main(int argc, char** argv) {
  if ((argc != 6 && argc != 7 && argc != 9) ||
      (std::strcmp(argv[5], "deferred") != 0 && std::strcmp(argv[5], "configured") != 0)) {
    std::cerr << "Usage: " << argv[0]
              << " YAML IPV4 PORT BYTES {deferred|configured}"
                 " [rx-host | tx-device [LOCAL_IPV4 LOCAL_PORT]]\n";
    return 1;
  }
  try {
    const auto port = number(argv[3], 1, UINT16_MAX, "port");
    const auto bytes = number(argv[4], 1, UINT64_MAX, "bytes");
    const bool deferred = std::strcmp(argv[5], "deferred") == 0;
    if (argc == 6 || (argc == 7 && std::strcmp(argv[6], "rx-host") == 0)) {
      test_receiver(argv[1], argv[2], port, bytes, deferred, argc == 6);
    } else if (std::strcmp(argv[6], "tx-device") == 0) {
      test_sender(argv[1], argv[2], port, bytes, deferred, argc == 9 ? argv[7] : "",
                  argc == 9 ? number(argv[8], 0, UINT16_MAX, "local port") : 0);
    } else {
      throw std::runtime_error("Unknown TCP device memory test mode");
    }
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
