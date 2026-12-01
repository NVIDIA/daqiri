// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "mgbe_pmd_uapi.h"
#include <cstddef>
#include <cstdint>
#include <vector>

namespace mgbe {
struct FlowTerm {
  uint32_t value = 0, mask = 0;
  uint16_t offset = 0;  // Aligned byte offset; bits are in little-endian wire-word order.
};
struct FlowRule {
  std::vector<FlowTerm> terms;
  uint32_t channel = 0, id = 0;
};
// Accumulate arbitrary byte masks, including comparisons crossing word boundaries.
// Conflicting comparisons are rejected rather than weakened.
void add_flow_bytes(FlowRule& rule, uint16_t offset, const uint8_t* value, const uint8_t* mask,
                    size_t length);
mgbe_pmd_flow_program compile_flows(const std::vector<FlowRule>& rules, uint32_t fallback_channel,
                                    uint32_t queue_count,
                                    uint32_t max_entries = MGBE_PMD_MAX_FLOW_ENTRIES,
                                    uint32_t max_bytes = 256);
bool flow_matches(const FlowRule& rule, const void* frame, size_t length);
}  // namespace mgbe
