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

#include "mgbe_flow.hpp"
#include "mgbe_flow_validate.h"
#include <array>
#include <algorithm>
#include <cassert>
#include <functional>
#include <stdexcept>
#include <vector>

namespace {
void rejects(const std::function<void()>& f) {
  bool rejected = false;
  try {
    f();
  } catch (const std::invalid_argument&) {
    rejected = true;
  }
  assert(rejected);
}
// Model the documented NC/OKI semantics independently of the rule builder.
unsigned route(const mgbe_pmd_flow_program& p, const uint8_t* packet, size_t size) {
  for (unsigned pc = 0; pc < p.count;) {
    const auto& e = p.entries[pc];
    uint32_t word = 0;
    bool available = true;
    for (unsigned b = 0; b < 4; ++b) {
      if (!(e.mask & (255U << (8 * b)))) continue;
      if (size_t(e.offset) + b >= size) {
        available = false;
        break;
      }
      word |= uint32_t(packet[e.offset + b]) << (8 * b);
    }
    const bool match = available && (word & e.mask) == e.value;
    if (e.flags == MGBE_PMD_FLOW_ROUTE) {
      if (match) return e.channel;
      ++pc;
    } else {
      pc = match ? pc + 1 : e.next;
    }
  }
  assert(false);
  return 999;
}
}  // namespace
int main() {
  std::array<uint8_t, 256> packet{};
  mgbe::FlowRule a{{}, 1, 71}, b{{}, 2, 72};
  const uint8_t value[] = {0x12, 0x34, 0x56, 0x78};
  const uint8_t mask[] = {255, 255, 0xf0, 255};
  mgbe::add_flow_bytes(a, 3, value, mask, 4);  // Aligned comparisons split at word boundary.
  const uint8_t suffix = 0xab, all = 255;
  mgbe::add_flow_bytes(a, 33, &suffix, &all, 1);
  mgbe::add_flow_bytes(b, 3, value, mask, 4);
  auto p = mgbe::compile_flows({a, b}, 3, 4);
  assert(mgbe_pmd_valid_flow_program(&p, 4, 256, 256));
  std::copy(value, value + 4, packet.begin() + 3);
  packet[5] |= 0xf;  // Unmasked bits never participate.
  packet[33] = suffix;
  assert(route(p, packet.data(), packet.size()) == 1);
  assert(mgbe::flow_matches(a, packet.data(), packet.size()));
  packet[33] ^= 1;
  assert(route(p, packet.data(), packet.size()) == 2);
  assert(!mgbe::flow_matches(a, packet.data(), packet.size()));
  packet[3] ^= 1;
  assert(route(p, packet.data(), packet.size()) == 3);
  assert(route(p, packet.data(), 3) == 3);
  assert(!mgbe::flow_matches(a, packet.data(), 3));
  const uint8_t bad = 0xff;
  rejects([&] { mgbe::add_flow_bytes(a, 3, &bad, &all, 1); });
  rejects([&] { mgbe::add_flow_bytes(a, 255, value, mask, 4); });
  rejects([&] { mgbe::compile_flows({a}, 0, 1); });     // Invalid destination.
  rejects([&] { mgbe::compile_flows({a}, 3, 4, 3); });  // Must reserve catch-all.
  rejects([&] { mgbe::compile_flows({a}, 3, 4, 256, 32); });
  auto invalid = [&](const std::function<void(mgbe_pmd_flow_program&)>& change) {
    auto copy = p;
    change(copy);
    assert(!mgbe_pmd_valid_flow_program(&copy, 4, 256, 256));
  };
  invalid([](auto& c) { c.abi = 0; });
  invalid([](auto& c) { c.count = 257; });
  invalid([](auto& c) { c.entries[0].offset = 2; });
  invalid([](auto& c) { c.entries[0].offset = 256; });
  invalid([](auto& c) { c.entries[0].value |= ~c.entries[0].mask; });
  invalid([](auto& c) { c.entries[0].next = 0; });
  invalid([](auto& c) { c.entries[0].next = 1; });
  invalid([](auto& c) { c.entries[0].next = c.count; });
  invalid([](auto& c) { c.entries[c.count - 1].channel = 4; });
  invalid([](auto& c) { c.entries[c.count - 1].flags = 2; });
  invalid([](auto& c) { c.entries[c.count - 1].mask = 1; });
  assert(!mgbe_pmd_valid_flow_program(&p, 0, 256, 256));
  assert(!mgbe_pmd_valid_flow_program(&p, 4, 2, 256));
  auto empty = mgbe::compile_flows({}, 0, 1);
  assert(empty.count == 1 && route(empty, nullptr, 0) == 0);
}
