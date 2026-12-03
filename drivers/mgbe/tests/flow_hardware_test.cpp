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

// Explicit MAC-loopback classification check; never registered with CTest.
#include "src/engines/mgbe/mgbe_flow.h"
#include "mgbe_pmd.hpp"
#include <arpa/inet.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace {
void require(bool ok, const char* what) {
  if (!ok) throw std::runtime_error(what);
}
using Frame = std::array<uint8_t, 128>;
void be16(Frame& p, size_t off, unsigned v) {
  p[off] = v >> 8;
  p[off + 1] = v;
}
uint16_t sum(const uint8_t* p, size_t len, uint32_t seed = 0) {
  for (size_t i = 0; i < len; ++i) seed += uint32_t(p[i]) << (i % 2 ? 0 : 8);
  while (seed >> 16) seed = (seed & 65535) + (seed >> 16);
  return uint16_t(~seed);
}
void checksum(Frame& p, unsigned version, unsigned proto, unsigned ihl, bool vlan) {
  const unsigned ip = vlan ? 18 : 14, l4 = ip + ihl * 4, size = p.size() - l4;
  const unsigned check = l4 + (proto == 17 ? 6 : 16);
  be16(p, check, 0);
  uint32_t seed = size + proto;
  const unsigned addr = ip + (version == 4 ? 12 : 8), bytes = version == 4 ? 8 : 32;
  for (unsigned i = 0; i < bytes; i += 2) seed += (unsigned(p[addr + i]) << 8) | p[addr + i + 1];
  auto value = sum(p.data() + l4, size, seed);
  be16(p, check, value ? value : 65535);
  if (version == 4) {
    be16(p, ip + 10, 0);
    be16(p, ip + 10, sum(p.data() + ip, ihl * 4));
  }
}
Frame network(const uint8_t* mac, unsigned version, unsigned proto, unsigned ihl, bool vlan) {
  Frame p{};
  std::copy_n(mac, 6, p.data());
  std::copy_n(mac, 6, p.data() + 6);
  const unsigned ip = vlan ? 18 : 14;
  if (vlan) {
    be16(p, 12, 0x8100);
    be16(p, 14, 37);
  }
  be16(p, ip - 2, version == 4 ? 0x800 : 0x86dd);
  if (version == 4) {
    p[ip] = 0x40 | ihl;
    be16(p, ip + 2, p.size() - ip);
    p[ip + 8] = 64;
    p[ip + 9] = proto;
    p[ip + 12] = p[ip + 16] = 192;
    p[ip + 14] = p[ip + 18] = 2;
    p[ip + 15] = 2;
    p[ip + 19] = 1;
  } else {
    p[ip] = 0x60;
    be16(p, ip + 4, p.size() - ip - 40);
    p[ip + 6] = proto;
    p[ip + 7] = 64;
    p[ip + 8] = p[ip + 24] = 0x20;
    p[ip + 9] = p[ip + 25] = 1;
    p[ip + 23] = 2;
    p[ip + 39] = 1;
  }
  const unsigned l4 = ip + ihl * 4;
  be16(p, l4, 10000);
  be16(p, l4 + 2, 9000);
  if (proto == 17)
    be16(p, l4 + 4, p.size() - l4);
  else {
    p[l4 + 12] = 0x50;
    p[l4 + 13] = 0x10;
  }
  checksum(p, version, proto, ihl, vlan);
  return p;
}
void exchange(mgbe::Device& d, const Frame& p, unsigned destination, size_t length = 128) {
  auto& tx = d.queue(0);
  auto* buffer = tx.tx_buffer();
  require(buffer, "TX credit");
  std::copy(p.begin(), p.end(), buffer);
  require(tx.submit(length), "TX submit");
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (std::chrono::steady_clock::now() < deadline) {
    for (unsigned q = 0; q < d.queue_count(); ++q) {
      mgbe::Packet rx;
      if (!d.queue(q).receive(&rx, 1)) continue;
      if (q != destination)
        std::cerr << "expected queue=" << destination << " actual=" << q << '\n';
      require(q == destination, "wrong hardware queue");
      require(rx.length == length && !memcmp(rx.data, p.data(), length), "payload corruption");
      d.queue(q).release(rx);
      tx.reclaim();
      return;
    }
    tx.reclaim();
  }
  const auto stats = d.hardware_stats();
  std::cerr << "timeout destination=" << destination << " MAC TX=" << stats.tx_frames
            << " RX=" << stats.rx_frames << " CRC=" << stats.rx_crc_errors
            << " overflow=" << stats.rx_fifo_overflows << '\n';
  for (unsigned q = 0; q < d.queue_count(); ++q)
    std::cerr << "queue=" << q << " RX=" << d.queue(q).counters().rx_packets
              << " errors=" << d.queue(q).counters().rx_errors << '\n';
  throw std::runtime_error("hardware classification timeout");
}
void check(const std::string& device, unsigned ihl, bool flex = false, bool ecpri = false) {
  mgbe::Device d(device, 64, 1500, 4);
  daqiri::InterfaceConfig port{};
  port.rx_.queues_.resize(3);
  daqiri::FlowConfig f{};
  f.id_ = 71;
  f.action_.id_ = 2;
  auto& m = f.match_;
  m.type_ = daqiri::FlowMatchType::IPV4_UDP;
  m.udp_src_ = 10000;
  m.udp_dst_ = 9000;
  m.ipv4_src_ = inet_addr("192.0.2.2");
  m.ipv4_dst_ = inet_addr("192.0.2.1");
  Frame matched = network(d.queue().info().mac, 4, 17, ihl, false), missed = matched;
  be16(missed, 14 + ihl * 4 + 2, 9001);
  checksum(missed, 4, 17, ihl, false);
  if (flex) {
    m = {};
    m.type_ = daqiri::FlowMatchType::FLEX_ITEM;
    port.rx_.flex_items_.push_back({"sample", 9, 9000, 3});
    m.flex_item_match_ = {9, 0x12345678, 0xffff00ff};
    matched[45] = 0x12;
    matched[46] = 0x34;
    matched[47] = 0xaa;
    matched[48] = 0x78;
    missed = matched;
    missed[46] ^= 1;
    checksum(matched, 4, 17, 5, false);
    checksum(missed, 4, 17, 5, false);
  }
  if (ecpri) {
    m = {};
    m.type_ = daqiri::FlowMatchType::ECPRI;
    m.ecpri_match_ = {true, 0, true, 0x1234};
    be16(matched, 12, 0xaefe);
    matched[14] = 0x10;
    matched[15] = 0;
    be16(matched, 16, 110);
    be16(matched, 18, 0x1234);
    missed = matched;
    missed[19] ^= 1;
  }
  port.rx_.flows_ = {f};
  if (!ecpri) {
    auto ip_only = f;
    ip_only.id_ = 73;
    ip_only.action_.id_ = 1;
    ip_only.match_ = {};
    ip_only.match_.ipv4_src_ = inet_addr("198.51.100.7");
    port.rx_.flows_.push_back(ip_only);
  }
  auto rules = daqiri::build_mgbe_flows(port);
  // A second ordered Ethernet rule exercises AND guards and a distinct channel.
  mgbe::FlowRule second{{}, 1, 72};
  const uint8_t value = 0xf0, mask = 255;
  mgbe::add_flow_bytes(second, 6, &value, &mask, 1);
  rules.push_back(second);
  const auto caps = d.flow_capabilities();
  require(caps.supported, "FRP capability");
  const auto program = mgbe::compile_flows(rules, 3, 4, caps.max_entries, caps.max_bytes);
  d.configure_flows(program);
  d.enable_mac_loopback();
  d.start();
  for (unsigned i = 0; i < 128; ++i) {
    exchange(d, matched, 2);
    exchange(d, missed, 3);
    auto other = missed;
    other[6] = 0xf0;
    exchange(d, other, 1);
  }
  // These packet formats are outside the shared IPv4/UDP match. They must
  // reach the fallback channel, including when their ports happen to agree.
  if (!ecpri) {
    for (const auto& unmatched : {network(d.queue().info().mac, 4, 6, 5, false),
                                  network(d.queue().info().mac, 6, 17, 10, false),
                                  network(d.queue().info().mac, 4, 17, 5, true)})
      exchange(d, unmatched, 3);
    auto ip_only = network(d.queue().info().mac, 4, 6, 5, false);
    const auto source = inet_addr("198.51.100.7");
    std::memcpy(ip_only.data() + 26, &source, 4);
    checksum(ip_only, 4, 6, 5, false);
    exchange(d, ip_only, 1);
    ip_only = network(d.queue().info().mac, 4, 17, 5, false);
    std::memcpy(ip_only.data() + 26, &source, 4);
    checksum(ip_only, 4, 17, 5, false);
    exchange(d, ip_only, 1);
    ip_only[29] ^= 1;
    checksum(ip_only, 4, 17, 5, false);
    exchange(d, ip_only, 3);
  }
  if (flex) {
    // A legal, empty UDP datagram is shorter than this flex item. Hardware
    // bypasses FRP to channel zero: the engine reserves it for isolation TAP.
    // Use an IPv4 IHL of 15 to place the flex comparison past the frame.
    auto options = network(d.queue().info().mac, 4, 17, 15, false);
    be16(options, 16, 68);
    be16(options, 78, 8);
    be16(options, 80, 0);
    be16(options, 24, 0);
    be16(options, 24, sum(options.data() + 14, 60));
    exchange(d, options, 0, 82);
    std::fill_n(options.data(), 6, 255);
    exchange(d, options, 0, 82);
    std::fill_n(options.data(), 6, 2);  // Promiscuous, nonlocal unicast bypass.
    exchange(d, options, 0, 82);
  }
  std::cout << "PASS IPv4/UDP ihl=" << ihl << " flex=" << flex << " ecpri=" << ecpri
            << " entries=" << program.count << " checked="
            << (ecpri  ? 384
                : flex ? 393
                       : 390)
            << '\n';
}
}  // namespace
int main(int argc, char** argv) {
  try {
    require(argc == 2 || (argc == 3 && std::string(argv[2]) == "flex"),
            "usage: daqiri_mgbe_flow_hardware_test /dev/mgbe-pmd-mgbe0_0 [flex]");
    if (argc == 3) {
      check(argv[1], 5, true);
      return 0;
    }
    check(argv[1], 5);
    check(argv[1], 15);
    check(argv[1], 5, true);
    check(argv[1], 5, false, true);
  } catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
