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

// Explicit MAC-loopback DMA/ownership check. Never registered with CTest.
#include "mgbe_pmd.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
void require(bool value, const char* message) {
  if (!value) throw std::runtime_error(message);
}
void pattern(uint8_t* p, size_t length, uint32_t sequence, const uint8_t* mac) {
  for (size_t i = 0; i < length; ++i) p[i] = uint8_t(sequence ^ (sequence >> 8) ^ i * 131U);
  std::memcpy(p, mac, 6);
  std::memcpy(p + 6, mac, 6);
  p[12] = 0x88;
  p[13] = 0xb5;
  std::memcpy(p + 14, &sequence, sizeof(sequence));
}
void check(const char* path, size_t frame, uint32_t rx_count, uint32_t tx_count) {
  mgbe::Device device(path, 64, frame > 1514 ? 9000 : 1500, 1, {{rx_count, tx_count}});
  device.enable_mac_loopback();
  device.start();
  auto& q = device.queue();
  std::array<uint8_t, 9014> expected{};
  const auto& info = q.info();
  auto exchange = [&](uint32_t sequence) {
    pattern(expected.data(), frame, sequence, info.mac);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    uint8_t* tx = nullptr;
    while (!(tx = q.tx_buffer())) {
      require(std::chrono::steady_clock::now() < deadline, "TX descriptor timeout");
      std::this_thread::yield();
    }
    std::memcpy(tx, expected.data(), frame);
    require(q.submit(frame), "TX submission failed");
    mgbe::Packet rx{};
    while (!q.receive(&rx, 1)) {
      q.reclaim();
      if (std::chrono::steady_clock::now() >= deadline) {
        const auto stats = device.hardware_stats();
        std::cerr << "MAC TX=" << stats.tx_frames << " RX=" << stats.rx_frames
                  << " CRC=" << stats.rx_crc_errors << " FIFO=" << stats.rx_fifo_overflows
                  << " sequence=" << sequence << '\n';
        throw std::runtime_error("RX descriptor timeout");
      }
      std::this_thread::yield();
    }
    require(rx.length == frame && !std::memcmp(rx.data, expected.data(), frame),
            "RX payload differs from TX");
    q.reclaim();
    return rx;
  };
  std::vector<mgbe::Packet> held;
  std::vector<bool> seen(rx_count);
  for (uint32_t i = 0; i < rx_count; ++i) {
    auto packet = exchange(i);
    require(packet.slot < rx_count && !seen[packet.slot], "RX reused an application-owned slot");
    seen[packet.slot] = true;
    held.push_back(packet);
  }
  for (uint32_t i = 0; i < rx_count; ++i) {
    pattern(expected.data(), frame, i, info.mac);
    require(!std::memcmp(held[i].data, expected.data(), frame), "held RX payload was overwritten");
  }
  for (size_t i = held.size(); i-- > 1;) q.release(held[i]);
  for (uint32_t i = rx_count; i < rx_count + tx_count * 2; ++i) {
    auto packet = exchange(i);
    require(packet.slot != held[0].slot, "held first packet blocked ownership isolation");
    q.release(packet);
    pattern(expected.data(), frame, 0, info.mac);
    require(!std::memcmp(held[0].data, expected.data(), frame), "first RX payload was overwritten");
  }
  q.release(held[0]);
  std::cout << "PASS frame=" << frame << " ring=" << info.ring_size << " RX pool=" << rx_count
            << " TX pool=" << tx_count << '\n';
}
}  // namespace
int main(int argc, char** argv) {
  if (argc != 2) {
    std::cerr << "usage: mgbe_pool_hardware_test /dev/mgbe-pmd-mgbe0_0\n";
    return 2;
  }
  try {
    {
      mgbe::Device large(argv[1], 4096, 1500, 1, {{65536, 51200}});
      require(
          large.queue().info().rx_pool_size == 65536 && large.queue().info().tx_pool_size == 51200,
          "large pool dimensions changed");
      std::memset(large.queue().tx_buffer_at(51199), 0xa5, 1514);
      require(large.queue().tx_buffer_at(51199)[1513] == 0xa5, "last TX chunk mapping failed");
    }
    check(argv[1], 60, 2053, 1537);
    check(argv[1], 8192, 259, 257);
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
