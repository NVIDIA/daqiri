// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <daqiri/daqiri.h>
#include "tcp_devmem_probe_common.h"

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
  ~Shutdown() { daqiri::shutdown(); }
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

void verify(const void* gpu, size_t length, uint64_t offset, std::vector<uint8_t>& scratch) {
  cudaPointerAttributes attributes{};
  if (cudaPointerGetAttributes(&attributes, gpu) != cudaSuccess ||
      attributes.type != cudaMemoryTypeDevice) {
    throw std::runtime_error("DAQIRI did not return a device pointer");
  }
  scratch.resize(length);
  if (cudaMemcpy(scratch.data(), gpu, length, cudaMemcpyDeviceToHost) != cudaSuccess) {
    throw std::runtime_error("Could not read DAQIRI device data");
  }
  for (size_t i = 0; i < length; ++i) {
    if (scratch[i] != stream_byte(offset + i)) {
      throw std::runtime_error("Unexpected byte at TCP stream offset " + std::to_string(offset + i));
    }
  }
}

void test_receiver(const char* yaml, const char* address, uint16_t port, uint64_t bytes,
                   bool deferred) {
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
    wait_for([&] { return socket_accept_tcp(listener, &conn); }, Status::NOT_READY,
             Status::SUCCESS, "TCP accept");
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
    wait_for([&] { return get_rx_burst(&raw, conn, false); }, Status::NULL_PTR,
             Status::SUCCESS, "TCP device RX burst");
    Burst burst(raw, &free_all_packets_and_burst_rx);
    for (int i = 0; i < static_cast<int>(get_num_packets(raw)); ++i) {
      const auto length = get_packet_length(raw, i);
      if (length == 0 || length > bytes - received || get_connection_id(raw) != conn) {
        throw std::runtime_error("Invalid DAQIRI burst metadata");
      }
      verify(get_packet_ptr(raw, i), length, received, scratch);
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
  verify(get_packet_ptr(retained.get(), 0), get_packet_length(retained.get(), 0), 0, scratch);
  std::cout << "verified_device_bytes=" << received << " fragments=" << fragments << '\n';
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 6 || (std::strcmp(argv[5], "deferred") != 0 &&
                    std::strcmp(argv[5], "configured") != 0)) {
    std::cerr << "Usage: " << argv[0] << " YAML IPV4 PORT BYTES {deferred|configured}\n";
    return 1;
  }
  try {
    test_receiver(argv[1], argv[2], number(argv[3], 1, UINT16_MAX, "port"),
                  number(argv[4], 1, UINT64_MAX, "bytes"), std::strcmp(argv[5], "deferred") == 0);
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
