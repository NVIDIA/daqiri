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
#include <algorithm>
#include <stdexcept>

namespace mgbe {
void add_flow_bytes(FlowRule& rule, uint16_t offset, const uint8_t* value, const uint8_t* mask,
                    size_t length) {
  if (!value || !mask || size_t(offset) + length > 256)
    throw std::invalid_argument("MGBE match exceeds parser byte range");
  for (size_t i = 0; i < length; ++i) {
    if (!mask[i]) continue;
    const uint16_t word = (offset + i) & ~uint16_t(3);
    auto found = std::find_if(rule.terms.begin(), rule.terms.end(),
                              [word](const auto& term) { return term.offset == word; });
    if (found == rule.terms.end()) {
      rule.terms.push_back({0, 0, word});
      found = rule.terms.end() - 1;
    }
    const auto shift = ((offset + i) & 3) * 8;
    const uint32_t bits = uint32_t(value[i] & mask[i]) << shift;
    const uint32_t enabled = uint32_t(mask[i]) << shift;
    if ((found->value ^ bits) & found->mask & enabled)
      throw std::invalid_argument("conflicting MGBE match fields");
    found->value = (found->value & ~enabled) | bits;
    found->mask |= enabled;
  }
  std::sort(rule.terms.begin(), rule.terms.end(),
            [](const auto& a, const auto& b) { return a.offset < b.offset; });
}
mgbe_pmd_flow_program compile_flows(const std::vector<FlowRule>& rules, uint32_t fallback,
                                    uint32_t queues, uint32_t max_entries, uint32_t max_bytes) {
  if (!queues || queues > MGBE_PMD_MAX_QUEUES || fallback >= queues || !max_entries ||
      max_entries > MGBE_PMD_MAX_FLOW_ENTRIES || max_bytes < 4 || max_bytes > 256)
    throw std::invalid_argument("invalid MGBE flow capabilities");
  mgbe_pmd_flow_program program{};
  program.abi = MGBE_PMD_ABI;
  for (const auto& rule : rules) {
    const size_t count = std::max(size_t(1), rule.terms.size());
    if (rule.channel >= queues || program.count + count >= max_entries)
      throw std::invalid_argument("MGBE flow table or queue capacity exceeded");
    const auto next = program.count + count;
    for (size_t i = 0; i < count; ++i) {
      const auto term = rule.terms.empty() ? FlowTerm{} : rule.terms[i];
      if ((term.offset & 3) || uint32_t(term.offset) + 4 > max_bytes || (term.value & ~term.mask))
        throw std::invalid_argument("unsupported MGBE match offset or mask");
      auto& entry = program.entries[program.count++];
      entry.value = term.value;
      entry.mask = term.mask;
      entry.offset = term.offset;
      if (i + 1 == count) {
        entry.flags = MGBE_PMD_FLOW_ROUTE;
        entry.channel = rule.channel;
      } else {
        entry.next = next;
      }
    }
  }
  auto& last = program.entries[program.count++];
  last.flags = MGBE_PMD_FLOW_ROUTE;
  last.channel = fallback;
  return program;
}
bool flow_matches(const FlowRule& rule, const void* frame, size_t length) {
  const auto* bytes = static_cast<const uint8_t*>(frame);
  if (!bytes) return false;
  for (const auto& term : rule.terms) {
    uint32_t word = 0;
    for (unsigned i = 0; i < 4; ++i) {
      if (!(term.mask & (0xffU << (i * 8)))) continue;
      if (size_t(term.offset) + i >= length) return false;
      word |= uint32_t(bytes[term.offset + i]) << (i * 8);
    }
    if ((word & term.mask) != term.value) return false;
  }
  return true;
}
}  // namespace mgbe
