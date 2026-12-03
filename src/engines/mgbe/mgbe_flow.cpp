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

#include "mgbe_flow.h"
#include <algorithm>
#include <stdexcept>
#include <set>

namespace daqiri {
namespace {
void octet(mgbe::FlowRule& r, unsigned off, uint8_t val, uint8_t mask = 255) {
  mgbe::add_flow_bytes(r, off, &val, &mask, 1);
}
void be16(mgbe::FlowRule& r, unsigned off, uint16_t val, uint16_t mask = 65535) {
  const uint8_t bytes[] = {uint8_t(val >> 8), uint8_t(val)};
  const uint8_t masks[] = {uint8_t(mask >> 8), uint8_t(mask)};
  mgbe::add_flow_bytes(r, off, bytes, masks, 2);
}
void be32(mgbe::FlowRule& r, unsigned off, uint32_t val, uint32_t mask) {
  if (off > 252) throw std::invalid_argument("MGBE flex match exceeds parser byte range");
  const uint8_t bytes[] = {uint8_t(val >> 24), uint8_t(val >> 16), uint8_t(val >> 8), uint8_t(val)};
  const uint8_t masks[] = {uint8_t(mask >> 24), uint8_t(mask >> 16), uint8_t(mask >> 8),
                           uint8_t(mask)};
  mgbe::add_flow_bytes(r, off, bytes, masks, 4);
}
void exact(mgbe::FlowRule& r, unsigned off, const uint8_t* value, size_t size) {
  const uint8_t mask[16] = {255, 255, 255, 255, 255, 255, 255, 255,
                            255, 255, 255, 255, 255, 255, 255, 255};
  mgbe::add_flow_bytes(r, off, value, mask, size);
}
}  // namespace
std::vector<mgbe::FlowRule> build_mgbe_flows(const InterfaceConfig& port) {
  std::set<uint16_t> flex_ids;
  for (const auto& f : port.rx_.flex_items_)
    if (!flex_ids.insert(f.id_).second) throw std::invalid_argument("duplicate MGBE flex item ID");
  std::vector<mgbe::FlowRule> rules;
  for (const auto& flow : port.rx_.flows_) {
    const auto actions = flow_config_actions(flow);
    if (actions.size() != 1 || actions[0].type_ != FlowType::QUEUE ||
        flow_queue_ids(actions[0]).size() != 1)
      throw std::invalid_argument(
          "MGBE hardware rules require one queue action; RSS groups and transforms are "
          "unsupported");
    mgbe::FlowRule base;
    base.id = flow.id_;
    base.channel = flow_queue_ids(actions[0])[0];
    if (base.channel >= port.rx_.queues_.size())
      throw std::invalid_argument("invalid MGBE flow queue");
    const auto& match = flow.match_;
    if (match.ethernet_match_.match_dst_) exact(base, 0, match.ethernet_match_.dst_.data(), 6);
    if (match.ethernet_match_.match_src_) exact(base, 6, match.ethernet_match_.src_.data(), 6);
    if (match.type_ == FlowMatchType::ETHERNET) {
      if (!match.ethernet_match_.match_dst_ && !match.ethernet_match_.match_src_)
        throw std::invalid_argument("empty MGBE Ethernet match");
      rules.push_back(std::move(base));
      continue;
    }
    if (match.type_ == FlowMatchType::ECPRI) {
      be16(base, 12, 0xaefe);
      const auto& e = match.ecpri_match_;
      if (e.match_msg_type_) octet(base, 15, e.msg_type_);
      if (e.match_id_) {
        if (!e.match_msg_type_ || e.msg_type_ > 2)
          throw std::invalid_argument("unsupported MGBE eCPRI identifier layout");
        be16(base, 18, e.id_);
      }
      rules.push_back(std::move(base));
      continue;
    }
    uint16_t src_port = 0, dst_port = 0;
    const FlexItemConfig* flex = nullptr;
    if (match.type_ == FlowMatchType::IPV4_UDP) {
      src_port = match.udp_src_;
      dst_port = match.udp_dst_;
      if (!src_port && !dst_port && match.ipv4_src_ == INADDR_ANY &&
          match.ipv4_dst_ == INADDR_ANY && !match.ipv4_len_) {
        if (base.terms.empty()) throw std::invalid_argument("empty MGBE flow match");
        rules.push_back(std::move(base));
        continue;
      }
      if (match.ipv4_src_ != INADDR_ANY)
        exact(base, 26, reinterpret_cast<const uint8_t*>(&match.ipv4_src_), 4);
      if (match.ipv4_dst_ != INADDR_ANY)
        exact(base, 30, reinterpret_cast<const uint8_t*>(&match.ipv4_dst_), 4);
      if (match.ipv4_len_) be16(base, 16, match.ipv4_len_);
    } else if (match.type_ == FlowMatchType::FLEX_ITEM) {
      const auto found = std::find_if(
          port.rx_.flex_items_.begin(), port.rx_.flex_items_.end(),
          [&](const auto& f) { return f.id_ == match.flex_item_match_.flex_item_id_; });
      if (found == port.rx_.flex_items_.end() || !found->udp_dst_port_)
        throw std::invalid_argument("unknown MGBE flex item or zero UDP activation port");
      flex = &*found;
      dst_port = flex->udp_dst_port_;
    } else {
      throw std::invalid_argument("unsupported MGBE match type");
    }
    constexpr unsigned ip = 14;
    be16(base, 12, 0x0800);
    octet(base, ip, 0x40, 0xf0);
    // Match the shared ConnectX semantics: address/length-only criteria do
    // not constrain the IP protocol. UDP ports/flex activation do.
    if (src_port || dst_port || flex) octet(base, ip + 9, IPPROTO_UDP);
    if (!src_port && !dst_port && !flex) {
      rules.push_back(std::move(base));
      continue;
    }
    // Port fields exist only in a first IPv4 fragment. Enumerate every legal
    // IHL instead of silently assuming a 20-byte IPv4 header.
    be16(base, ip + 6, 0, 0x1fff);
    for (unsigned ihl = 5; ihl <= 15; ++ihl) {
      auto r = base;
      octet(r, ip, ihl, 0x0f);
      const unsigned transport = ip + ihl * 4;
      if (src_port) be16(r, transport, src_port);
      if (dst_port) be16(r, transport + 2, dst_port);
      if (flex)
        be32(r, transport + 8 + flex->offset_, match.flex_item_match_.val_,
             match.flex_item_match_.mask_);
      rules.push_back(std::move(r));
    }
  }
  return rules;
}
}  // namespace daqiri
