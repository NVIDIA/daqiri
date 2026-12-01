// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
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
    NetworkMatch n;
    const FlexItemConfig* flex = nullptr;
    if (match.type_ == FlowMatchType::NETWORK) {
      n = match.network_match_;
    } else if (match.type_ == FlowMatchType::IPV4_UDP) {
      n.src_port_ = match.udp_src_;
      n.dst_port_ = match.udp_dst_;
      n.match_src_ = match.ipv4_src_ != INADDR_ANY;
      n.match_dst_ = match.ipv4_dst_ != INADDR_ANY;
      std::copy_n(reinterpret_cast<const uint8_t*>(&match.ipv4_src_), 4, n.src_.data());
      std::copy_n(reinterpret_cast<const uint8_t*>(&match.ipv4_dst_), 4, n.dst_.data());
    } else if (match.type_ == FlowMatchType::FLEX_ITEM) {
      const auto found = std::find_if(
          port.rx_.flex_items_.begin(), port.rx_.flex_items_.end(),
          [&](const auto& f) { return f.id_ == match.flex_item_match_.flex_item_id_; });
      if (found == port.rx_.flex_items_.end() || !found->udp_dst_port_)
        throw std::invalid_argument("unknown MGBE flex item or zero UDP activation port");
      flex = &*found;
      n.dst_port_ = flex->udp_dst_port_;
    } else {
      throw std::invalid_argument("unsupported MGBE match type");
    }
    if ((n.version_ != 4 && n.version_ != 6) || (n.protocol_ != 6 && n.protocol_ != 17) ||
        (n.match_vlan_ && n.vlan_id_ > 4095))
      throw std::invalid_argument("invalid MGBE network match");
    const unsigned ip = n.match_vlan_ ? 18 : 14;
    if (n.match_vlan_) {
      be16(base, 12, 0x8100);
      be16(base, 14, n.vlan_id_, 0x0fff);
    }
    be16(base, ip - 2, n.version_ == 4 ? 0x0800 : 0x86dd);
    octet(base, ip, n.version_ << 4, 0xf0);
    octet(base, ip + (n.version_ == 4 ? 9 : 6), n.protocol_);
    if (n.match_src_)
      exact(base, ip + (n.version_ == 4 ? 12 : 8), n.src_.data(), n.version_ == 4 ? 4 : 16);
    if (n.match_dst_)
      exact(base, ip + (n.version_ == 4 ? 16 : 24), n.dst_.data(), n.version_ == 4 ? 4 : 16);
    if (match.type_ == FlowMatchType::IPV4_UDP && match.ipv4_len_)
      be16(base, ip + 2, match.ipv4_len_);
    if (!n.src_port_ && !n.dst_port_ && !flex) {
      rules.push_back(std::move(base));
      continue;
    }
    // Port fields exist only in a first IPv4 fragment. Enumerate every legal
    // IHL instead of silently assuming a 20-byte IPv4 header. IPv6 NETWORK
    // means a base-header next-header match (extension chains go to fallback).
    if (n.version_ == 4) be16(base, ip + 6, 0, 0x1fff);
    for (unsigned ihl = n.version_ == 4 ? 5 : 10; ihl <= (n.version_ == 4 ? 15U : 10U); ++ihl) {
      auto r = base;
      if (n.version_ == 4) octet(r, ip, ihl, 0x0f);
      const unsigned transport = ip + ihl * 4;
      if (n.src_port_) be16(r, transport, n.src_port_);
      if (n.dst_port_) be16(r, transport + 2, n.dst_port_);
      if (flex)
        be32(r, transport + 8 + flex->offset_, match.flex_item_match_.val_,
             match.flex_item_match_.mask_);
      rules.push_back(std::move(r));
    }
  }
  return rules;
}
}  // namespace daqiri
