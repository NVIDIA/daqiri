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

#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <arpa/inet.h>
#include <algorithm>
#include <array>
#include <cassert>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <limits>

#include "src/engine.h"
#include "src/engine_init_status.h"
#include "src/metrics.h"
#include <daqiri/daqiri.h>
#include <daqiri/logging.hpp>
#include <daqiri/pcie_abi.h>
#if DAQIRI_ENGINE_DPDK
#include <rte_mbuf.h>
#include <rte_memcpy.h>
#include <rte_ethdev.h>
#endif

#define ASSERT_DAQIRI_ENGINE_INITIALIZED() \
  assert(g_daqiri_engine != nullptr && "DAQIRI Engine is not initialized")
namespace daqiri {

// Declare a static global variable for the engine
static Engine* g_daqiri_engine = nullptr;

namespace {

void reset_active_engine() {
  Engine* engine = g_daqiri_engine;
  g_daqiri_engine = nullptr;
  if (engine != nullptr) {
    engine->shutdown();
  }
  EngineFactory::reset();
}

constexpr size_t kEthAddrLength = 6;
constexpr size_t kEthAddrOctetLength = 2;

int hex_digit_value(char digit) {
  const unsigned char c = static_cast<unsigned char>(digit);
  if (c >= '0' && c <= '9') { return c - '0'; }
  if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
  if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
  return -1;
}

Status parse_eth_addr(std::array<char, kEthAddrLength>* dst,
                      const std::string& addr) {
  if (dst == nullptr) { return Status::NULL_PTR; }

  std::array<char, kEthAddrLength> parsed = {};
  size_t offset = 0;

  for (size_t octet = 0; octet < kEthAddrLength; ++octet) {
    if (offset + kEthAddrOctetLength > addr.size()) {
      return Status::INVALID_PARAMETER;
    }

    const int high = hex_digit_value(addr[offset]);
    const int low = hex_digit_value(addr[offset + 1]);
    if (high < 0 || low < 0) { return Status::INVALID_PARAMETER; }

    parsed[octet] = static_cast<char>((high << 4) | low);
    offset += kEthAddrOctetLength;

    if (octet + 1 == kEthAddrLength) {
      if (offset != addr.size()) { return Status::INVALID_PARAMETER; }
      continue;
    }

    if (offset >= addr.size() || addr[offset] != ':') {
      return Status::INVALID_PARAMETER;
    }
    ++offset;
  }

  *dst = parsed;
  return Status::SUCCESS;
}

bool parse_u64_scalar(const YAML::Node& node, uint64_t* value) {
  return node && value != nullptr && detail::parse_yaml_integer(node, *value);
}

bool parse_u16_field(const YAML::Node& node, const char* key, uint16_t* value) {
  uint64_t parsed = 0;
  if (!parse_u64_scalar(node[key], &parsed) || parsed > std::numeric_limits<uint16_t>::max()) {
    return false;
  }
  *value = static_cast<uint16_t>(parsed);
  return true;
}

bool parse_u8_field(const YAML::Node& node, const char* key, uint8_t* value) {
  uint64_t parsed = 0;
  if (!parse_u64_scalar(node[key], &parsed) || parsed > std::numeric_limits<uint8_t>::max()) {
    return false;
  }
  *value = static_cast<uint8_t>(parsed);
  return true;
}

bool parse_u32_field(const YAML::Node& node, const char* key, uint32_t* value) {
  uint64_t parsed = 0;
  if (!parse_u64_scalar(node[key], &parsed) || parsed > std::numeric_limits<uint32_t>::max()) {
    return false;
  }
  *value = static_cast<uint32_t>(parsed);
  return true;
}

YAML::Node nested_or_self(const YAML::Node& node, const char* key) {
  const YAML::Node nested = node[key];
  return nested ? nested : node;
}

bool parse_flow_action_config(const YAML::Node& action_node, FlowAction& action) {
  if (!action_node || !action_node.IsMap()) {
    DAQIRI_LOG_ERROR("Flow action must be a map");
    return false;
  }

  try {
    action.type_ = flow_type_from_string(action_node["type"].as<std::string>());
  } catch (const std::exception& e) {
    DAQIRI_LOG_ERROR("Error parsing flow action type: {}", e.what());
    return false;
  }

  if (action.type_ == FlowType::QUEUE) {
    if (!detail::validate_yaml_mapping_keys(action_node, {"type", "id", "ids"}, "flow action")) {
      return false;
    }
    if (action_node["id"] && action_node["ids"]) {
      DAQIRI_LOG_ERROR("Queue flow action must use either 'id' or 'ids', not both");
      return false;
    }
    action.ids_.clear();
    if (action_node["ids"]) {
      const YAML::Node ids = action_node["ids"];
      if (!ids.IsSequence() || ids.size() == 0) {
        DAQIRI_LOG_ERROR("Queue flow action 'ids' must be a non-empty sequence");
        return false;
      }
      action.ids_.reserve(ids.size());
      for (const auto& id_node : ids) {
        uint64_t parsed = 0;
        if (!parse_u64_scalar(id_node, &parsed) || parsed > std::numeric_limits<uint16_t>::max()) {
          DAQIRI_LOG_ERROR("Queue flow action 'ids' entries must be 16-bit integers");
          return false;
        }
        action.ids_.push_back(static_cast<uint16_t>(parsed));
      }
    } else if (!parse_u16_field(action_node, "id", &action.id_)) {
      DAQIRI_LOG_ERROR("Queue flow action requires integer 'id' or non-empty 'ids'");
      return false;
    }
    return true;
  }

  if (action.type_ == FlowType::VLAN_PUSH || action.type_ == FlowType::VLAN_POP) {
    const YAML::Node vlan = nested_or_self(action_node, "vlan");
    if (action_node["vlan"].IsDefined()) {
      if (!detail::validate_yaml_mapping_keys(action_node, {"type", "vlan"}, "VLAN flow action") ||
          !detail::validate_yaml_mapping_keys(vlan, {"vlan_id", "pcp", "dei", "ethertype"},
                                              "VLAN flow action.vlan")) {
        return false;
      }
    } else {
      const bool valid_keys =
          action.type_ == FlowType::VLAN_PUSH
              ? detail::validate_yaml_mapping_keys(
                    action_node, {"type", "vlan_id", "pcp", "dei", "ethertype"}, "VLAN flow action")
              : detail::validate_yaml_mapping_keys(action_node, {"type"}, "VLAN flow action");
      if (!valid_keys) {
        return false;
      }
    }
    if (action.type_ == FlowType::VLAN_PUSH) {
      if (!parse_u16_field(vlan, "vlan_id", &action.vlan_.vlan_id_)) {
        DAQIRI_LOG_ERROR("vlan_push action requires integer 'vlan_id'");
        return false;
      }
      if (vlan["pcp"] && !parse_u8_field(vlan, "pcp", &action.vlan_.pcp_)) {
        DAQIRI_LOG_ERROR("vlan_push action has invalid 'pcp'");
        return false;
      }
      if (vlan["dei"] && !parse_u8_field(vlan, "dei", &action.vlan_.dei_)) {
        DAQIRI_LOG_ERROR("vlan_push action has invalid 'dei'");
        return false;
      }
      if (vlan["ethertype"] && !parse_u16_field(vlan, "ethertype", &action.vlan_.ethertype_)) {
        DAQIRI_LOG_ERROR("vlan_push action has invalid 'ethertype'");
        return false;
      }
    }
    return true;
  }

  const YAML::Node tunnel = nested_or_self(action_node, "tunnel");
  const std::initializer_list<const char*> tunnel_keys = {"type",           "outer_eth_src",
                                                          "outer_eth_dst",  "outer_ipv4_src",
                                                          "outer_ipv4_dst", "outer_ipv4_ttl",
                                                          "outer_ipv4_tos", "outer_udp_src",
                                                          "outer_udp_dst",  "vni",
                                                          "gre_protocol",   "tni",
                                                          "flow_id"};
  if (action_node["tunnel"].IsDefined()) {
    if (!detail::validate_yaml_mapping_keys(action_node, {"type", "tunnel"},
                                            "tunnel flow action") ||
        !detail::validate_yaml_mapping_keys(tunnel, tunnel_keys, "tunnel flow action.tunnel")) {
      return false;
    }
  } else if (!detail::validate_yaml_mapping_keys(
                 action_node,
                 {"type", "tunnel_type", "outer_eth_src", "outer_eth_dst", "outer_ipv4_src",
                  "outer_ipv4_dst", "outer_ipv4_ttl", "outer_ipv4_tos", "outer_udp_src",
                  "outer_udp_dst", "vni", "gre_protocol", "tni", "flow_id"},
                 "tunnel flow action")) {
    return false;
  }
  try {
    const YAML::Node type_node = tunnel["type"] ? tunnel["type"] : action_node["tunnel_type"];
    action.tunnel_.type_ = tunnel_type_from_string(type_node.as<std::string>());
  } catch (const std::exception& e) {
    DAQIRI_LOG_ERROR("tunnel action requires tunnel 'type': {}", e.what());
    return false;
  }

  if (!detail::parse_optional_yaml_scalar(tunnel, "outer_eth_src", std::string{},
                                          action.tunnel_.outer_eth_src_, "tunnel") ||
      !detail::parse_optional_yaml_scalar(tunnel, "outer_eth_dst", std::string{},
                                          action.tunnel_.outer_eth_dst_, "tunnel") ||
      !detail::parse_optional_yaml_scalar(tunnel, "outer_ipv4_src", std::string{},
                                          action.tunnel_.outer_ipv4_src_, "tunnel") ||
      !detail::parse_optional_yaml_scalar(tunnel, "outer_ipv4_dst", std::string{},
                                          action.tunnel_.outer_ipv4_dst_, "tunnel")) {
    return false;
  }
  if (tunnel["outer_ipv4_ttl"] &&
      !parse_u8_field(tunnel, "outer_ipv4_ttl", &action.tunnel_.outer_ipv4_ttl_)) {
    DAQIRI_LOG_ERROR("tunnel action has invalid 'outer_ipv4_ttl'");
    return false;
  }
  if (tunnel["outer_ipv4_tos"] &&
      !parse_u8_field(tunnel, "outer_ipv4_tos", &action.tunnel_.outer_ipv4_tos_)) {
    DAQIRI_LOG_ERROR("tunnel action has invalid 'outer_ipv4_tos'");
    return false;
  }
  if (tunnel["outer_udp_src"] &&
      !parse_u16_field(tunnel, "outer_udp_src", &action.tunnel_.outer_udp_src_)) {
    DAQIRI_LOG_ERROR("tunnel action has invalid 'outer_udp_src'");
    return false;
  }
  if (tunnel["outer_udp_dst"] &&
      !parse_u16_field(tunnel, "outer_udp_dst", &action.tunnel_.outer_udp_dst_)) {
    DAQIRI_LOG_ERROR("tunnel action has invalid 'outer_udp_dst'");
    return false;
  }
  if (tunnel["vni"] && !parse_u32_field(tunnel, "vni", &action.tunnel_.vni_)) {
    DAQIRI_LOG_ERROR("tunnel action has invalid 'vni'");
    return false;
  }
  if (tunnel["gre_protocol"] &&
      !parse_u16_field(tunnel, "gre_protocol", &action.tunnel_.gre_protocol_)) {
    DAQIRI_LOG_ERROR("tunnel action has invalid 'gre_protocol'");
    return false;
  }
  if (tunnel["tni"] && !parse_u32_field(tunnel, "tni", &action.tunnel_.tni_)) {
    DAQIRI_LOG_ERROR("tunnel action has invalid 'tni'");
    return false;
  }
  if (tunnel["flow_id"] && !parse_u8_field(tunnel, "flow_id", &action.tunnel_.flow_id_)) {
    DAQIRI_LOG_ERROR("tunnel action has invalid 'flow_id'");
    return false;
  }

  return true;
}

}  // namespace

const std::unordered_map<LogLevel::Level, std::string> LogLevel::level_to_string_map = {
    {TRACE, "trace"},
    {DEBUG, "debug"},
    {INFO, "info"},
    {WARN, "warn"},
    {ERROR, "error"},
    {CRITICAL, "critical"},
    {OFF, "off"},
};

const std::unordered_map<std::string, LogLevel::Level> LogLevel::string_to_level_map = {
    {"trace", TRACE},
    {"debug", DEBUG},
    {"info", INFO},
    {"warn", WARN},
    {"error", ERROR},
    {"critical", CRITICAL},
    {"off", OFF},
};

[[deprecated("Use create_tx_burst_params() instead")]] BurstParams* create_burst_params() {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->create_tx_burst_params();
}

BurstParams* create_tx_burst_params() {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->create_tx_burst_params();
}

void initialize_engine(Engine* engine) {
  g_daqiri_engine = engine;
}

Engine* get_active_engine() {
  return g_daqiri_engine;
}

EngineType get_engine_type() {
  return EngineFactory::get_engine_type();
}

StreamType get_stream_type() {
  return EngineFactory::get_stream_type();
}

template <typename Config>
EngineType get_engine_type(const Config& config) {
  return EngineFactory::get_engine_type(config);
}

namespace detail {

bool validate_socket_memory(const NetworkConfig& config) {
  const auto protocol = config.common_.protocol;
  if (protocol != SocketProtocol::TCP && protocol != SocketProtocol::UDP) {
    return true;
  }

  const auto device_region = [&](const std::string& name) -> const MemoryRegionConfig* {
    const auto it = config.mrs_.find(name);
    return it != config.mrs_.end() && it->second.kind_ == MemoryKind::DEVICE ? &it->second
                                                                             : nullptr;
  };

  for (const auto& intf : config.ifs_) {
    for (const auto& tx : intf.tx_.queues_) {
      for (const auto& name : tx.common_.mrs_) {
        const auto* mr = device_region(name);
        if (!mr) {
          continue;
        }
        if (protocol != SocketProtocol::TCP || intf.tx_.queues_.size() != 1 ||
            tx.common_.mrs_.size() != 1 || !mr->owned_ || mr->buf_size_ == 0 ||
            mr->buf_size_ > std::numeric_limits<int>::max() || mr->num_bufs_ == 0 ||
            intf.address_.empty() || tx.common_.id_ < 0 ||
            tx.common_.id_ > std::numeric_limits<uint16_t>::max()) {
          DAQIRI_LOG_ERROR(
              "Device socket TX region '{}' requires TCP, one TX queue with a valid queue ID, "
              "one DAQIRI-owned region with a buffer size in [1, INT_MAX] and a positive buffer "
              "count, "
              "and the NIC netdev name in address",
              name);
          return false;
        }
      }
    }
    for (const auto& rx : intf.rx_.queues_) {
      for (const auto& name : rx.common_.mrs_) {
        const auto* mr = device_region(name);
        if (!mr) {
          continue;
        }
        if (protocol != SocketProtocol::TCP || intf.rx_.queues_.size() != 1 ||
            rx.common_.mrs_.size() != 1 || !mr->owned_ || mr->buf_size_ == 0 ||
            mr->num_bufs_ == 0 || intf.address_.empty() || rx.common_.id_ < 0 ||
            rx.common_.id_ > std::numeric_limits<uint16_t>::max()) {
          DAQIRI_LOG_ERROR(
              "Device socket RX region '{}' requires TCP, one RX queue with a valid queue ID, "
              "one DAQIRI-owned region with positive dimensions, and the NIC netdev name in "
              "address",
              name);
          return false;
        }
        if (rx.poll_mode_ != QueuePollMode::INDIRECT) {
          DAQIRI_LOG_ERROR("Device socket RX region '{}' requires indirect polling", name);
          return false;
        }
      }
    }
  }
  return true;
}

bool validate_pcie_config(const NetworkConfig& config) {
  if (config.common_.stream_type != StreamType::PCIE) {
    return true;
  }

  bool valid = true;
  if (config.common_.engine != EngineType::DEFAULT ||
      (config.common_.engine_type != EngineType::UNKNOWN &&
       config.common_.engine_type != EngineType::DEFAULT)) {
    DAQIRI_LOG_ERROR("stream_type 'pcie' does not accept an engine selection");
    valid = false;
  }
  if (config.common_.protocol != SocketProtocol::INVALID) {
    DAQIRI_LOG_ERROR("stream_type 'pcie' does not accept a socket protocol");
    valid = false;
  }
  if (config.common_.loopback_ != LoopbackType::DISABLED &&
      config.common_.loopback_ != LoopbackType::LOOPBACK_TYPE_SW) {
    DAQIRI_LOG_ERROR("stream_type 'pcie' has an invalid loopback selection");
    valid = false;
  }

  if (config.ifs_.empty() || config.ifs_.size() > MAX_INTERFACES) {
    DAQIRI_LOG_ERROR("stream_type 'pcie' requires between one and {} interfaces", MAX_INTERFACES);
    valid = false;
  }

  std::unordered_map<std::string, std::string> mr_owners;
  auto validate_queue = [&](const CommonQueueConfig& queue, const std::string& owner,
                            uint64_t pacing_mbps) {
    if (queue.id_ < 0 || queue.id_ > UINT16_MAX) {
      DAQIRI_LOG_ERROR("PCIe queue '{}' id must be in the range [0, {}]", queue.name_, UINT16_MAX);
      valid = false;
    }
    if (queue.mrs_.size() != 1) {
      DAQIRI_LOG_ERROR("PCIe queue '{}' must reference exactly one memory region", queue.name_);
      valid = false;
      return;
    }
    if (!queue.offloads_.empty()) {
      DAQIRI_LOG_ERROR("PCIe queue '{}' does not support offloads", queue.name_);
      valid = false;
    }
    if (queue.split_boundary_ != 0 || queue.extra_queue_config_ != nullptr) {
      DAQIRI_LOG_ERROR("PCIe queue '{}' does not support HDS or engine-specific queue data",
                       queue.name_);
      valid = false;
    }
    if (pacing_mbps != 0) {
      DAQIRI_LOG_ERROR("PCIe queue '{}' does not support pacing_mbps", queue.name_);
      valid = false;
    }

    const auto& mr_name = queue.mrs_.front();
    const auto mr_it = config.mrs_.find(mr_name);
    if (mr_it == config.mrs_.end()) {
      DAQIRI_LOG_ERROR("PCIe queue '{}' references unknown memory region '{}'", queue.name_,
                       mr_name);
      valid = false;
      return;
    }

    const auto& mr = mr_it->second;
    if (mr.kind_ != MemoryKind::DEVICE) {
      DAQIRI_LOG_ERROR(
          "PCIe queue '{}' requires a kind: device memory region; '{}' is not "
          "device memory",
          queue.name_, mr_name);
      valid = false;
    }
    if (!mr.owned_) {
      DAQIRI_LOG_ERROR(
          "PCIe queue '{}' requires a DAQIRI-owned memory region; '{}' has "
          "owned: false",
          queue.name_, mr_name);
      valid = false;
    }
    constexpr size_t pcie_slot_alignment = 256;
    const bool slot_size_overflows =
        mr.buf_size_ > static_cast<size_t>(UINT32_MAX) - (pcie_slot_alignment - 1);
    const size_t slot_stride =
        slot_size_overflows ? 0
                            : (mr.buf_size_ + pcie_slot_alignment - 1) & ~(pcie_slot_alignment - 1);
    constexpr size_t gpu_allocation_alignment = 1U << 16;
    const bool region_size_overflows =
        slot_stride != 0 && (mr.num_bufs_ > std::numeric_limits<size_t>::max() / slot_stride ||
                             slot_stride * mr.num_bufs_ > std::numeric_limits<size_t>::max() -
                                                              (gpu_allocation_alignment - 1));
    if (mr.buf_size_ == 0 || mr.num_bufs_ == 0 || slot_size_overflows ||
        mr.num_bufs_ > UINT32_MAX || region_size_overflows) {
      DAQIRI_LOG_ERROR(
          "PCIe memory region '{}' must have non-zero, 32-bit-addressable fixed slots and a "
          "representable total size",
          mr_name);
      valid = false;
    }
    if (queue.batch_size_ <= 0 || static_cast<size_t>(queue.batch_size_) > mr.num_bufs_) {
      DAQIRI_LOG_ERROR("PCIe queue '{}' batch_size must be in the range [1, {}]", queue.name_,
                       mr.num_bufs_);
      valid = false;
    }

    const auto [owner_it, inserted] = mr_owners.emplace(mr_name, owner);
    if (!inserted) {
      DAQIRI_LOG_ERROR(
          "PCIe memory region '{}' is shared by '{}' and '{}'; each direction "
          "and interface requires a distinct memory region",
          mr_name, owner_it->second, owner);
      valid = false;
    }
  };

  for (const auto& intf : config.ifs_) {
    const auto& socket = intf.socket_;
    const bool has_socket_config =
        socket.mode_ != SocketMode::INVALID || !socket.local_addr_.empty() ||
        !socket.remote_addr_.empty() || !socket.local_ip_.empty() || !socket.remote_ip_.empty() ||
        socket.local_port_ != 0 || socket.remote_port_ != 0 || socket.max_payload_size_ != 0 ||
        socket.max_burst_interval_ms_ != 0 || socket.min_ipg_ns_ != 0 ||
        socket.retry_connect_s_ != 1;
    const bool has_roce_config = intf.roce_.transport_mode_ != RDMATransportMode::INVALID;
    const bool has_rdma_config = intf.rdma_.mode_ != RDMAMode::INVALID ||
                                 intf.rdma_.xmode_ != RDMATransportMode::INVALID ||
                                 intf.rdma_.port_ != 0;
    if (has_socket_config || has_roce_config || has_rdma_config) {
      DAQIRI_LOG_ERROR(
          "PCIe interface '{}' does not support socket, RoCE, or RDMA "
          "configuration",
          intf.name_);
      valid = false;
    }

    if (intf.rx_.queues_.size() > DAQIRI_PCIE_MAX_QUEUES_PER_DIRECTION ||
        intf.tx_.queues_.size() > DAQIRI_PCIE_MAX_QUEUES_PER_DIRECTION) {
      DAQIRI_LOG_ERROR("PCIe interface '{}' supports at most {} queues per direction", intf.name_,
                       DAQIRI_PCIE_MAX_QUEUES_PER_DIRECTION);
      valid = false;
    }
    if (intf.rx_.queues_.empty() && intf.tx_.queues_.empty()) {
      DAQIRI_LOG_ERROR("PCIe interface '{}' requires an RX or TX queue", intf.name_);
      valid = false;
    }
    if (intf.rx_.flow_isolation_ || intf.rx_.hardware_timestamps_ ||
        intf.rx_.dynamic_flow_capacity_ != 0 || !intf.rx_.flows_.empty() ||
        !intf.rx_.flex_items_.empty() || !intf.rx_.reorder_configs_.empty()) {
      DAQIRI_LOG_ERROR(
          "PCIe interface '{}' does not support RX flows, flow isolation, "
          "dynamic flows, flex items, reorder, or hardware timestamps",
          intf.name_);
      valid = false;
    }
    if (intf.tx_.accurate_send_ || !intf.tx_.flows_.empty()) {
      DAQIRI_LOG_ERROR("PCIe interface '{}' does not support TX flows or accurate_send",
                       intf.name_);
      valid = false;
    }

    std::unordered_set<int> rx_ids;
    for (const auto& rxq : intf.rx_.queues_) {
      if (!rx_ids.insert(rxq.common_.id_).second) {
        DAQIRI_LOG_ERROR("PCIe interface '{}' has duplicate RX queue id {}", intf.name_,
                         rxq.common_.id_);
        valid = false;
      }
      validate_queue(rxq.common_, intf.name_ + "/rx/" + rxq.common_.name_, 0);
    }
    std::unordered_set<int> tx_ids;
    for (const auto& txq : intf.tx_.queues_) {
      if (!tx_ids.insert(txq.common_.id_).second) {
        DAQIRI_LOG_ERROR("PCIe interface '{}' has duplicate TX queue id {}", intf.name_,
                         txq.common_.id_);
        valid = false;
      }
      validate_queue(txq.common_, intf.name_ + "/tx/" + txq.common_.name_, txq.pacing_mbps_);
    }
  }

  return valid;
}

}  // namespace detail

void free_packet(BurstParams* burst, int pkt) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  g_daqiri_engine->free_packet(burst, pkt);
}

void free_packet_segment(BurstParams* burst, int seg, int pkt) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  g_daqiri_engine->free_packet_segment(burst, seg, pkt);
}

uint32_t get_packet_length(BurstParams* burst, int idx) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->get_packet_length(burst, idx);
}

FlowId get_packet_flow_id(BurstParams* burst, int idx) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->get_packet_flow_id(burst, idx);
}

Status add_rx_flow_async(int port, const FlowRuleConfig& flow, FlowOpId* op_id) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->add_rx_flow_async(port, flow, op_id);
}

Status add_rx_flows_async(int port, const std::vector<FlowRuleConfig>& flows, FlowOpId* op_id) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->add_rx_flows_async(port, flows, op_id);
}

Status delete_flow_async(FlowId flow_id, FlowOpId* op_id) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->delete_flow_async(flow_id, op_id);
}

Status poll_flow_op(FlowOpResult* result) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->poll_flow_op(result);
}

Status add_memory_region_async(const MemoryRegionConfig& config, ResourceOpId* op_id) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->add_memory_region_async(config, nullptr, op_id);
}

Status add_memory_region_async(const MemoryRegionConfig& config,
                               const ExternalMemoryRegion& binding, ResourceOpId* op_id) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->add_memory_region_async(config, &binding, op_id);
}

Status delete_memory_region_async(const std::string& name, ResourceOpId* op_id) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->delete_memory_region_async(name, op_id);
}

Status add_rx_queue_async(int port, const RxQueueConfig& config, ResourceOpId* op_id) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->add_rx_queue_async(port, config, op_id);
}

Status delete_rx_queue_async(int port, int queue_id, ResourceOpId* op_id) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->delete_rx_queue_async(port, queue_id, op_id);
}

Status add_tx_queue_async(int port, const TxQueueConfig& config, ResourceOpId* op_id) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->add_tx_queue_async(port, config, op_id);
}

Status delete_tx_queue_async(int port, int queue_id, ResourceOpId* op_id) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->delete_tx_queue_async(port, queue_id, op_id);
}

Status poll_resource_op(ResourceOpResult* result) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->poll_resource_op(result);
}

Status get_packet_rx_timestamp(BurstParams* burst, int idx, uint64_t* timestamp_ns) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->get_packet_rx_timestamp(burst, idx, timestamp_ns);
}

Status request_packet_tx_timestamp(BurstParams* burst, int idx, TxTimestampId* id) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->request_packet_tx_timestamp(burst, idx, id);
}

Status get_packet_tx_timestamp(TxTimestampId id, uint64_t* timestamp_ns) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->get_packet_tx_timestamp(id, timestamp_ns);
}

Status release_tx_timestamp(TxTimestampId id) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->release_tx_timestamp(id);
}

uint64_t get_burst_tot_byte(BurstParams* burst) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->get_burst_tot_byte(burst);
}

uint32_t get_segment_packet_length(BurstParams* burst, int seg, int idx) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->get_segment_packet_length(burst, seg, idx);
}

void free_all_segment_packets(BurstParams* burst, int seg) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  g_daqiri_engine->free_all_segment_packets(burst, seg);
}

void free_all_burst_packets(BurstParams* burst) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  g_daqiri_engine->free_all_packets(burst);
}

void free_all_packets_and_burst_rx(BurstParams* burst) {
  free_all_burst_packets(burst);
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  g_daqiri_engine->free_rx_burst(burst);
}

void free_all_packets_and_burst_tx(BurstParams* burst) {
  free_all_burst_packets(burst);
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  g_daqiri_engine->free_tx_burst(burst);
}

void free_segment_packets_and_burst(BurstParams* burst, int seg) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  g_daqiri_engine->free_all_segment_packets(burst, seg);
  g_daqiri_engine->free_rx_burst(burst);
}

void format_eth_addr(char* dst, std::string addr) {
  if (dst == nullptr) {
    DAQIRI_LOG_ERROR("Invalid MAC address destination buffer");
    return;
  }

  std::array<char, kEthAddrLength> parsed = {};
  const Status status = parse_eth_addr(&parsed, addr);
  if (status != Status::SUCCESS) {
    DAQIRI_LOG_ERROR("Invalid MAC address format: {}", addr);
    std::fill_n(dst, kEthAddrLength, 0x00);
    return;
  }

  std::copy(parsed.begin(), parsed.end(), dst);
}

Status get_mac_addr(int port, char* mac) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->get_mac_addr(port, mac);
}

Status resolve_ipv4_mac(int port, uint32_t dst_host, char* mac, uint32_t timeout_ms) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->resolve_ipv4_mac(port, dst_host, mac, timeout_ms);
}

Status resolve_ipv4_mac(int port, const std::string& dst_addr, char* mac, uint32_t timeout_ms) {
  if (mac == nullptr) {
    return Status::NULL_PTR;
  }
  in_addr dst{};
  if (inet_pton(AF_INET, dst_addr.c_str(), &dst) != 1) {
    return Status::INVALID_PARAMETER;
  }
  return resolve_ipv4_mac(port, ntohl(dst.s_addr), mac, timeout_ms);
}

Status drop_all_traffic(int port) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->drop_all_traffic(port);
}

Status allow_all_traffic(int port) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->allow_all_traffic(port);
}

bool is_tx_burst_available(BurstParams* burst) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->is_tx_burst_available(burst);
}

int get_port_id(const std::string& key) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->get_port_id(key);
}

Status get_tx_packet_burst(BurstParams* burst) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->get_tx_packet_burst_checked(burst);
}

Status set_eth_header(BurstParams* burst, int idx, char* dst_addr) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->set_eth_header(burst, idx, dst_addr);
}

Status set_ipv4_header(BurstParams* burst, int idx, int ip_len, uint8_t proto,
                       unsigned int src_host, unsigned int dst_host) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->set_ipv4_header(burst, idx, ip_len, proto, src_host, dst_host);
}

Status set_udp_header(BurstParams* burst, int idx, int udp_len, uint16_t src_port,
                      uint16_t dst_port) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->set_udp_header(burst, idx, udp_len, src_port, dst_port);
}

Status set_udp_payload(BurstParams* burst, int idx, void* data, int len) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->set_udp_payload(burst, idx, data, len);
}

Status set_packet_lengths(BurstParams* burst, int idx, const std::initializer_list<int>& lens) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->set_packet_lengths(burst, idx, lens);
}

Status set_all_packet_lengths(BurstParams* burst, const std::initializer_list<int>& lens) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->set_all_packet_lengths(burst, lens);
}

Status set_packet_tx_time(BurstParams* burst, int idx, uint64_t time) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->set_packet_tx_time(burst, idx, time);
}

int64_t get_num_packets(BurstParams* burst) {
  return burst->hdr.hdr.num_pkts;
}

int64_t get_q_id(BurstParams* burst) {
  assert(burst != nullptr && "burst is null");
  return burst->hdr.hdr.q_id;
}

uintptr_t get_connection_id(const BurstParams* burst) {
  assert(burst != nullptr && "burst is null");
  return burst->transport_hdr.conn_id;
}

void set_connection_id(BurstParams* burst, uintptr_t conn_id) {
  assert(burst != nullptr && "burst is null");
  burst->transport_hdr.conn_id = conn_id;
}

void set_num_packets(BurstParams* burst, int64_t num) {
  assert(burst != nullptr && "burst is null");
  burst->hdr.hdr.num_pkts = num;
}

void set_header(BurstParams* burst, uint16_t port, uint16_t q, int64_t num, int segs) {
  assert(burst != nullptr && "burst is null");
  burst->hdr.hdr.num_pkts = num;
  burst->hdr.hdr.port_id = port;
  burst->hdr.hdr.q_id = q;
  burst->hdr.hdr.num_segs = segs;
  // Reset the running L2 byte total; the set_*_packet_lengths helpers accumulate
  // into it so the TX pacing path can read it without walking the burst.
  burst->hdr.hdr.nbytes = 0;
}

void free_tx_burst(BurstParams* burst) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  g_daqiri_engine->free_tx_burst(burst);
}

void free_tx_metadata(BurstParams* burst) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  g_daqiri_engine->free_tx_metadata(burst);
}

void free_rx_burst(BurstParams* burst) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  g_daqiri_engine->free_rx_burst(burst);
}

void free_rx_metadata(BurstParams* burst) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  g_daqiri_engine->free_rx_metadata(burst);
}

void* get_segment_packet_ptr(BurstParams* burst, int seg, int idx) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->get_segment_packet_ptr(burst, seg, idx);
}

void* get_packet_ptr(BurstParams* burst, int idx) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->get_packet_ptr(burst, idx);
}

void shutdown() {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  reset_active_engine();
  metrics::shutdown();
}

Status pause_rx() {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->pause_rx();
}

Status resume_rx() {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->resume_rx();
}

Status clone_tx_burst(const BurstParams* source, uint32_t shared_segment_mask,
                      BurstParams** clone) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->clone_tx_burst(source, shared_segment_mask, clone);
}

Status send_tx_burst(BurstParams* burst) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->send_tx_burst(burst);
}

Status send_tx_burst(EndpointId endpoint_id, uint16_t queue_id, BurstParams* burst) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->send_tx_burst(endpoint_id, queue_id, burst);
}

Status add_endpoint(const RawUdpEndpointConfig& config, EndpointId* endpoint_id) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->add_endpoint(config, endpoint_id);
}

Status get_endpoint_id(const std::string& name, EndpointId* endpoint_id) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->get_endpoint_id(name, endpoint_id);
}

Status delete_endpoint(EndpointId endpoint_id) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->delete_endpoint(endpoint_id);
}

Status delete_endpoint(const std::string& name) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->delete_endpoint(name);
}

Status wait_for_tx_idle(uint32_t timeout_ms) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->wait_for_tx_idle(timeout_ms);
}

Status get_rx_burst(BurstParams** burst, int port, int q) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->get_rx_burst(burst, port, q);
}

Status get_rx_burst(BurstParams** burst, int port) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->get_rx_burst(burst, port);
}

Status get_rx_burst(BurstParams** burst) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->get_rx_burst(burst);
}

Status get_rx_burst(BurstParams** burst, uintptr_t conn_id, bool server) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->get_rx_burst(burst, conn_id, server);
}

Status rdma_poll_receive_batch(uintptr_t conn_id, BurstParams** bursts, size_t capacity,
                               size_t* received) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->rdma_poll_receive_batch(conn_id, bursts, capacity, received);
}

Status rdma_repost_receive_batch(uintptr_t conn_id, BurstParams* const* bursts, size_t count,
                                 size_t* posted) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->rdma_repost_receive_batch(conn_id, bursts, count, posted);
}

Status set_reorder_cuda_stream(const std::string& interface_name,
                               const std::string& reorder_name,
                               cudaStream_t stream) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->set_reorder_cuda_stream(interface_name, reorder_name, stream);
}

Status get_reorder_burst_info(BurstParams* burst, ReorderBurstInfo* info) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->get_reorder_burst_info(burst, info);
}

Status get_reorder_missing_info(BurstParams* burst, ReorderMissingInfo* info) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->get_reorder_missing_info(burst, info);
}

uint16_t get_num_rx_queues(int port_id) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->get_num_rx_queues(port_id);
}

void flush_port_queue(int port, int queue) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  g_daqiri_engine->flush_port_queue(port, queue);
}

void print_stats() {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  g_daqiri_engine->print_stats();
}

Status daqiri_init(NetworkConfig& config) {
  static const MemoryRegionBindings no_bindings;
  return daqiri_init(config, no_bindings);
}

static Status daqiri_init_impl(NetworkConfig& config, const MemoryRegionBindings& bindings,
                               const DeviceMemoryPrefixes& prefixes) {
  if (g_daqiri_engine != nullptr) {
    DAQIRI_LOG_ERROR("DAQIRI is already initialized; call shutdown() before daqiri_init()");
    return Status::INTERNAL_ERROR;
  }

  if (!detail::validate_pcie_config(config)) {
    return Status::INVALID_PARAMETER;
  }

  if (config.common_.stream_type == StreamType::PCIE && !bindings.empty()) {
    DAQIRI_LOG_ERROR(
        "PCIe streams require DAQIRI-owned buffers and reject external memory bindings");
    return Status::INVALID_PARAMETER;
  }

#if !DAQIRI_ENABLE_PCIE
  if (config.common_.stream_type == StreamType::PCIE) {
    DAQIRI_LOG_ERROR(
        "stream_type 'pcie' is not available in this build; rebuild with "
        "-DDAQIRI_ENABLE_PCIE=ON");
    return Status::NOT_SUPPORTED;
  }
#endif

  if (config.common_.engine_type == EngineType::UNKNOWN) {
    if (is_explicit_engine_type(config.common_.engine)) {
      config.common_.engine_type = config.common_.engine;
    } else if (config.common_.stream_type != StreamType::INVALID) {
      config.common_.engine_type =
          engine_type_from_stream_type(config.common_.stream_type, config.common_.protocol);
      config.common_.engine = config.common_.engine_type;
    }
  }

  if (config.common_.stream_type != StreamType::INVALID &&
      is_explicit_engine_type(config.common_.engine_type) &&
      !engine_type_supports_stream_type(config.common_.engine_type,
                                         config.common_.stream_type)) {
    DAQIRI_LOG_ERROR("engine '{}' is not valid for stream_type '{}'",
                     config_engine_to_string(config.common_.engine_type),
                     stream_type_to_string(config.common_.stream_type));
    return Status::INVALID_PARAMETER;
  }

  if (config.common_.stream_type == StreamType::SOCKET &&
      config.common_.protocol != SocketProtocol::INVALID &&
      is_explicit_engine_type(config.common_.engine_type) &&
      !engine_type_supports_socket_protocol(config.common_.engine_type,
                                             config.common_.protocol)) {
    DAQIRI_LOG_ERROR("engine '{}' is not valid for transport '{}'",
                     config_engine_to_string(config.common_.engine_type),
                     socket_protocol_to_string(config.common_.protocol));
    return Status::INVALID_PARAMETER;
  }

  if (config.common_.stream_type == StreamType::SOCKET &&
      (config.common_.protocol == SocketProtocol::TCP ||
       config.common_.protocol == SocketProtocol::UDP)) {
    if (!bindings.empty() || !prefixes.empty()) {
      DAQIRI_LOG_ERROR(
          "External memory bindings and device prefixes are not supported for direct TCP/UDP "
          "sockets");
      return Status::NOT_SUPPORTED;
    }
    if (!detail::validate_socket_memory(config)) {
      return Status::INVALID_PARAMETER;
    }
  }

  if (config.common_.engine_type == EngineType::DPDK) {
    for (const auto& [name, binding] : bindings) {
      (void)binding;
      const auto mr = config.mrs_.find(name);
      if (mr != config.mrs_.end() && mr->second.kind_ == MemoryKind::HUGE) {
        DAQIRI_LOG_ERROR(
            "DPDK cannot safely retain caller-owned hugepage mapping '{}' across EAL cleanup; "
            "use kind=host, kind=host_pinned, or an ibverbs/RDMA engine",
            name);
        return Status::NOT_SUPPORTED;
      }
    }
  }

  EngineFactory::set_stream_type(config.common_.stream_type);
  EngineFactory::set_engine_type(config.common_.engine_type);

  auto engine = &(EngineFactory::get_active_engine());

  if (engine->set_external_memory_regions(config, bindings) != Status::SUCCESS ||
      engine->set_device_memory_prefixes(config, prefixes) != Status::SUCCESS) {
    reset_active_engine();
    metrics::shutdown();
    return Status::INVALID_PARAMETER;
  }

  const Status init_status = detail::EngineInitStatus::initialize(*engine, config);
  if (init_status != Status::SUCCESS) {
    reset_active_engine();
    metrics::shutdown();
    return init_status;
  }

  for (const auto& intf : config.ifs_) {
    const auto& rx = intf.rx_;
    auto port = engine->get_port_id(intf.address_);
    if (port < 0) {
      DAQIRI_LOG_ERROR("Failed to get port from name {}", intf.address_);
      reset_active_engine();
      metrics::shutdown();
      return Status::INVALID_PARAMETER;
    }
  }

  return Status::SUCCESS;
}

Status daqiri_init(NetworkConfig& config, const MemoryRegionBindings& bindings) {
  static const DeviceMemoryPrefixes no_prefixes;
  return daqiri_init_impl(config, bindings, no_prefixes);
}

namespace {

YAML::Node get_network_node(const YAML::Node& root) {
  if (root["daqiri"] && root["daqiri"]["cfg"]) { return root["daqiri"]["cfg"]; }
  return root;
}

Status parse_network_config_node(const YAML::Node& root, NetworkConfig& config) {
  try {
    if (root["daqiri"].IsDefined()) {
      const YAML::Node daqiri_node = root["daqiri"];
      if (!detail::validate_yaml_mapping_keys(daqiri_node, {"cfg"}, "daqiri")) {
        return Status::INVALID_PARAMETER;
      }
      if (!daqiri_node["cfg"].IsDefined()) {
        DAQIRI_LOG_ERROR("daqiri.cfg is required");
        return Status::INVALID_PARAMETER;
      }
    }
    const YAML::Node network_node = get_network_node(root);
    if (!network_node || !network_node.IsMap()) {
      DAQIRI_LOG_ERROR("Invalid YAML: expected top-level map for network configuration");
      return Status::INVALID_PARAMETER;
    }
    config = network_node.as<NetworkConfig>();
    return Status::SUCCESS;
  } catch (const YAML::Exception& e) {
    DAQIRI_LOG_ERROR("YAML parsing error: {}", e.what());
    return Status::INVALID_PARAMETER;
  } catch (const std::exception& e) {
    DAQIRI_LOG_ERROR("Failed to parse network configuration: {}", e.what());
    return Status::INTERNAL_ERROR;
  }
}

bool has_yaml_extension(const std::string& path_str) {
  std::filesystem::path path(path_str);
  std::string ext = path.extension().string();
  std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return ext == ".yaml" || ext == ".yml";
}

}  // namespace

Status parse_network_config_from_yaml_string(const std::string& yaml_string, NetworkConfig& config) {
  try {
    const YAML::Node root = YAML::Load(yaml_string);
    return parse_network_config_node(root, config);
  } catch (const YAML::Exception& e) {
    DAQIRI_LOG_ERROR("Failed to parse YAML string: {}", e.what());
    return Status::INVALID_PARAMETER;
  } catch (const std::exception& e) {
    DAQIRI_LOG_ERROR("Failed to parse YAML string: {}", e.what());
    return Status::INTERNAL_ERROR;
  }
}

Status parse_network_config_from_yaml_file(const std::string& yaml_path, NetworkConfig& config) {
  try {
    const YAML::Node root = YAML::LoadFile(yaml_path);
    return parse_network_config_node(root, config);
  } catch (const YAML::Exception& e) {
    DAQIRI_LOG_ERROR("Failed to parse YAML file '{}': {}", yaml_path, e.what());
    return Status::INVALID_PARAMETER;
  } catch (const std::exception& e) {
    DAQIRI_LOG_ERROR("Failed to parse YAML file '{}': {}", yaml_path, e.what());
    return Status::INTERNAL_ERROR;
  }
}

Status parse_network_config(const std::string& yaml_string_or_path, NetworkConfig& config) {
  std::error_code ec;
  const std::filesystem::path path(yaml_string_or_path);
  if (std::filesystem::exists(path, ec) && std::filesystem::is_regular_file(path, ec)) {
    return parse_network_config_from_yaml_file(yaml_string_or_path, config);
  }

  if (has_yaml_extension(yaml_string_or_path)) {
    DAQIRI_LOG_ERROR("YAML file '{}' does not exist", yaml_string_or_path);
    return Status::INVALID_PARAMETER;
  }

  return parse_network_config_from_yaml_string(yaml_string_or_path, config);
}

namespace {

size_t ceil_power_of_two(size_t value) {
  if (value <= 1) {
    return 1;
  }
  --value;
  for (size_t shift = 1; shift < sizeof(size_t) * 8; shift <<= 1) {
    value |= value >> shift;
  }
  return value + 1;
}

size_t ceil_to(size_t value, size_t alignment) {
  return (value + alignment - 1) & ~(alignment - 1);
}

EngineType effective_engine_type(const NetworkConfig& config) {
  if (is_explicit_engine_type(config.common_.engine_type)) {
    return config.common_.engine_type;
  }
  if (is_explicit_engine_type(config.common_.engine)) {
    return config.common_.engine;
  }
  return engine_type_from_stream_type(config.common_.stream_type, config.common_.protocol);
}

}  // namespace

Status get_memory_region_requirements(const NetworkConfig& config,
                                      MemoryRegionRequirements& requirements) {
  requirements.clear();
  const EngineType engine = effective_engine_type(config);
  if (engine == EngineType::SOCKET && config.common_.protocol != SocketProtocol::ROCE) {
    DAQIRI_LOG_ERROR("Direct TCP/UDP socket streams do not use configured memory-region pools");
    return Status::NOT_SUPPORTED;
  }

  std::unordered_map<std::string, size_t> queue_mr_batches;
  const auto record_queue = [&queue_mr_batches](const CommonQueueConfig& queue) {
    const size_t batch = static_cast<size_t>(std::max(0, queue.batch_size_));
    for (const auto& name : queue.mrs_) {
      queue_mr_batches[name] = std::max(queue_mr_batches[name], batch);
    }
  };
  for (const auto& intf : config.ifs_) {
    for (const auto& queue : intf.rx_.queues_) {
      record_queue(queue.common_);
    }
    for (const auto& queue : intf.tx_.queues_) {
      record_queue(queue.common_);
    }
  }

  constexpr size_t gpu_page_size = 1UL << 16;
  for (const auto& [name, mr] : config.mrs_) {
    MemoryRegionRequirement req;
    req.kind = mr.kind_;
    if (mr.kind_ == MemoryKind::NULL_MR) {
      requirements.emplace(name, req);
      continue;
    }
    req.num_bufs = mr.num_bufs_;
    switch (engine) {
      case EngineType::DPDK:
#if DAQIRI_ENGINE_DPDK
        req.slot_size = mr.buf_size_ + RTE_PKTMBUF_HEADROOM;
#else
        return Status::NOT_SUPPORTED;
#endif
        if (const auto batch = queue_mr_batches.find(name); batch != queue_mr_batches.end()) {
          constexpr size_t ring_size = 8192;
          const auto sizing = dpdk_memory_region_sizing(ring_size, batch->second);
          if (req.num_bufs < sizing.floor) {
            req.num_bufs = sizing.target;
          }
        }
        break;
      case EngineType::IBVERBS:
        req.slot_size = ceil_power_of_two(mr.buf_size_);
        break;
      case EngineType::RDMA:
        // Matches RdmaEngine::buffer_stride(): only GPU buffers keep GPU-page alignment.
        req.slot_size = ceil_to(mr.buf_size_, mr.kind_ == MemoryKind::DEVICE ? gpu_page_size : 128);
        break;
      default:
        DAQIRI_LOG_ERROR("Cannot compute memory requirements for engine {}",
                         static_cast<int>(engine));
        return Status::NOT_SUPPORTED;
    }
    if (engine == EngineType::DPDK) {
      req.alignment = gpu_page_size;
    } else if (engine == EngineType::IBVERBS && mr.kind_ == MemoryKind::DEVICE) {
      req.alignment = 4096;
    } else {
      req.alignment = mr.kind_ == MemoryKind::DEVICE ? 256 : 128;
    }
    if (req.slot_size != 0 && req.num_bufs > std::numeric_limits<size_t>::max() / req.slot_size) {
      DAQIRI_LOG_ERROR("Memory region '{}' size overflows", name);
      return Status::INVALID_PARAMETER;
    }
    req.capacity = ceil_to(req.slot_size * req.num_bufs, gpu_page_size);
    requirements.emplace(name, req);
  }
  return Status::SUCCESS;
}

Status daqiri_init_from_yaml_string(const std::string& yaml_string) {
  static const MemoryRegionBindings no_bindings;
  return daqiri_init_from_yaml_string(yaml_string, no_bindings);
}

Status daqiri_init_from_yaml_string(const std::string& yaml_string,
                                    const MemoryRegionBindings& bindings) {
  NetworkConfig config;
  const Status parse_status = parse_network_config_from_yaml_string(yaml_string, config);
  if (parse_status != Status::SUCCESS) { return parse_status; }
  return daqiri_init(config, bindings);
}

Status daqiri_init_from_yaml_file(const std::string& yaml_path) {
  static const MemoryRegionBindings no_bindings;
  return daqiri_init_from_yaml_file(yaml_path, no_bindings);
}

Status daqiri_init_from_yaml_file(const std::string& yaml_path,
                                  const MemoryRegionBindings& bindings) {
  static const DeviceMemoryPrefixes no_prefixes;
  return daqiri_init_from_yaml_file(yaml_path, bindings, no_prefixes);
}

Status daqiri_init_from_yaml_file(const std::string& yaml_path,
                                  const MemoryRegionBindings& bindings,
                                  const DeviceMemoryPrefixes& prefixes) {
  NetworkConfig config;
  const Status parse_status = parse_network_config_from_yaml_file(yaml_path, config);
  if (parse_status != Status::SUCCESS) { return parse_status; }
  return daqiri_init_impl(config, bindings, prefixes);
}

Status daqiri_init(const std::string& yaml_string_or_path) {
  static const MemoryRegionBindings no_bindings;
  return daqiri_init(yaml_string_or_path, no_bindings);
}

Status daqiri_init(const std::string& yaml_string_or_path, const MemoryRegionBindings& bindings) {
  NetworkConfig config;
  const Status parse_status = parse_network_config(yaml_string_or_path, config);
  if (parse_status != Status::SUCCESS) { return parse_status; }
  return daqiri_init(config, bindings);
}

// Generic socket functions
Status socket_connect_to_server(const std::string& server_addr, uint16_t server_port,
                                uintptr_t* conn_id) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->socket_connect_to_server(server_addr, server_port, conn_id);
}

Status socket_connect_to_server(const std::string& server_addr, uint16_t server_port,
                                const std::string& src_addr, uintptr_t* conn_id) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->socket_connect_to_server(server_addr, server_port, src_addr, conn_id);
}

Status socket_get_port_queue(uintptr_t conn_id, uint16_t* port, uint16_t* queue) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->socket_get_port_queue(conn_id, port, queue);
}

Status socket_bind_udp(const std::string& local_addr, uint16_t local_port, uintptr_t* conn_id,
                       uint16_t* bound_port) {
  if (conn_id) *conn_id = 0;
  if (bound_port) *bound_port = 0;
  return g_daqiri_engine
             ? g_daqiri_engine->socket_bind_udp(local_addr, local_port, conn_id, bound_port)
             : Status::NOT_READY;
}

Status socket_connect_udp(const std::string& remote_addr, uint16_t remote_port,
                          const std::string& local_addr, uint16_t local_port, uintptr_t* conn_id,
                          uint16_t* bound_port) {
  if (conn_id) *conn_id = 0;
  if (bound_port) *bound_port = 0;
  return g_daqiri_engine ? g_daqiri_engine->socket_connect_udp(remote_addr, remote_port, local_addr,
                                                               local_port, conn_id, bound_port)
                         : Status::NOT_READY;
}

Status socket_listen_tcp(const std::string& local_addr, uint16_t local_port, uintptr_t* listener_id,
                         uint16_t* bound_port) {
  if (listener_id) *listener_id = 0;
  if (bound_port) *bound_port = 0;
  return g_daqiri_engine
             ? g_daqiri_engine->socket_listen_tcp(local_addr, local_port, listener_id, bound_port)
             : Status::NOT_READY;
}

Status socket_accept_tcp(uintptr_t listener_id, uintptr_t* conn_id) {
  if (conn_id) *conn_id = 0;
  return g_daqiri_engine ? g_daqiri_engine->socket_accept_tcp(listener_id, conn_id)
                         : Status::NOT_READY;
}

Status socket_connect_tcp(const std::string& remote_addr, uint16_t remote_port,
                          const std::string& local_addr, uint16_t local_port, uintptr_t* conn_id,
                          uint16_t* bound_port) {
  if (conn_id) *conn_id = 0;
  if (bound_port) *bound_port = 0;
  return g_daqiri_engine ? g_daqiri_engine->socket_connect_tcp(remote_addr, remote_port, local_addr,
                                                               local_port, conn_id, bound_port)
                         : Status::NOT_READY;
}

Status socket_close(uintptr_t socket_id) {
  return g_daqiri_engine ? g_daqiri_engine->socket_close(socket_id) : Status::NOT_READY;
}

Status socket_get_server_conn_id(const std::string& server_addr, uint16_t server_port,
                                 uintptr_t* conn_id) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->socket_get_server_conn_id(server_addr, server_port, conn_id);
}

Status socket_setsockopt(uintptr_t conn_id, int level, int optname, const void* optval,
                         size_t optlen) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->socket_setsockopt(conn_id, level, optname, optval, optlen);
}

// RDMA Functions
Status rdma_connect_to_server(const std::string& server_addr, uint16_t server_port,
                              uintptr_t* conn_id) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->rdma_connect_to_server(server_addr, server_port, conn_id);
}

Status rdma_connect_to_server(const std::string& server_addr, uint16_t server_port,
                              const std::string& src_addr, uintptr_t* conn_id) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->rdma_connect_to_server(server_addr, server_port, src_addr, conn_id);
}

Status rdma_get_port_queue(uintptr_t conn_id, uint16_t* port, uint16_t* queue) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->rdma_get_port_queue(conn_id, port, queue);
}

Status rdma_get_server_conn_id(const std::string& server_addr, uint16_t server_port,
                               uintptr_t* conn_id) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->rdma_get_server_conn_id(server_addr, server_port, conn_id);
}

Status rdma_set_header(BurstParams* burst, RDMAOpCode op_code, uintptr_t conn_id, bool is_server,
                       int num_pkts, uint64_t wr_id, const std::string& local_mr_name) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->rdma_set_header(
      burst, op_code, conn_id, is_server, num_pkts, wr_id, local_mr_name);
}

Status rdma_set_header(BurstParams* burst, RDMAOpCode op_code, uintptr_t conn_id, bool is_server,
                       int num_pkts, uint64_t wr_id, const std::string& local_mr_name,
                       uint32_t immediate_data) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  if (op_code != RDMAOpCode::RDMA_WRITE_IMM) {
    return Status::INVALID_PARAMETER;
  }
  return g_daqiri_engine->rdma_set_header(burst, op_code, conn_id, is_server, num_pkts, wr_id,
                                          local_mr_name, immediate_data);
}

Status rdma_get_immediate_data(BurstParams* burst, uint32_t* immediate_data) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->rdma_get_immediate_data(burst, immediate_data);
}

Status rdma_get_immediate_data(BurstParams* burst, uint32_t* immediate_data,
                               uint32_t* write_length) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->rdma_get_immediate_data(burst, immediate_data, write_length);
}

Status rdma_get_memory_region(uintptr_t conn_id, const std::string& mr_name,
                              RDMAMemoryRegion* region) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->rdma_get_memory_region(conn_id, mr_name, region);
}

Status rdma_set_remote_memory(BurstParams* burst, const RDMAMemoryRegion& region, uint64_t offset) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->rdma_set_remote_memory(burst, region, offset);
}

RDMAOpCode rdma_get_opcode(BurstParams* burst) {
  ASSERT_DAQIRI_ENGINE_INITIALIZED();
  return g_daqiri_engine->rdma_get_opcode(burst);
}

};  // namespace daqiri

/**
 * @brief Parse flow configuration from a YAML node.
 *
 * @param flow_item The YAML node containing the flow configuration.
 * @param flow The FlowConfig object to populate.
 * @return true if parsing was successful, false otherwise.
 */
bool YAML::convert<daqiri::NetworkConfig>::parse_flow_config(
    const YAML::Node& flow_item, daqiri::FlowConfig& flow) {
  struct in_addr addr;
  if (!daqiri::detail::validate_yaml_mapping_keys(
          flow_item, {"name", "id", "match", "action", "actions"}, "flow")) {
    return false;
  }
  try {
    flow.name_ = flow_item["name"].as<std::string>();
    if (!daqiri::detail::parse_yaml_integer(flow_item["id"], flow.id_)) {
      DAQIRI_LOG_ERROR("Flow ID must be a 32-bit unsigned integer");
      return false;
    }
  } catch (const std::exception& e) {
    DAQIRI_LOG_ERROR("Error parsing FlowConfig: {}", e.what());
    return false;
  }

  if (flow_item["action"] && flow_item["actions"]) {
    DAQIRI_LOG_ERROR("Flow '{}' must use either 'action' or 'actions', not both", flow.name_);
    return false;
  }
  flow.actions_.clear();
  if (flow_item["actions"]) {
    if (!flow_item["actions"].IsSequence() || flow_item["actions"].size() == 0) {
      DAQIRI_LOG_ERROR("Flow '{}' has invalid or empty 'actions'", flow.name_);
      return false;
    }
    for (const auto& action_node : flow_item["actions"]) {
      daqiri::FlowAction action;
      if (!daqiri::parse_flow_action_config(action_node, action)) {
        DAQIRI_LOG_ERROR("Failed to parse action in flow '{}'", flow.name_);
        return false;
      }
      flow.actions_.push_back(action);
    }
  } else if (flow_item["action"]) {
    daqiri::FlowAction action;
    if (!daqiri::parse_flow_action_config(flow_item["action"], action)) {
      DAQIRI_LOG_ERROR("Failed to parse legacy action in flow '{}'", flow.name_);
      return false;
    }
    flow.actions_.push_back(action);
  } else {
    DAQIRI_LOG_ERROR("Flow '{}' requires 'action' or 'actions'", flow.name_);
    return false;
  }
  flow.action_ = flow.actions_.front();
  for (const auto& action : flow.actions_) {
    if (action.type_ == daqiri::FlowType::QUEUE) {
      flow.action_ = action;
      break;
    }
  }
  flow.backend_config_ = nullptr;

  memset(&flow.match_, 0, sizeof(flow.match_));
  flow.match_.type_ = daqiri::FlowMatchType::IPV4_UDP;

  const YAML::Node match = flow_item["match"];
  if (match.IsDefined() && !daqiri::detail::validate_yaml_mapping_keys(
                               match,
                               {"udp_src", "udp_dst", "ipv4_len", "ipv4_src", "ipv4_dst",
                                "flex_item_id", "val", "mask", "ethernet", "ecpri"},
                               "flow.match")) {
    return false;
  }

  const YAML::Node ecpri_node = match.IsDefined() ? match["ecpri"] : YAML::Node{};
  const YAML::Node ethernet_node = match.IsDefined() ? match["ethernet"] : YAML::Node{};
  if (match.IsDefined() && ethernet_node.IsDefined()) {
    if (!ethernet_node.IsMap()) {
      DAQIRI_LOG_ERROR("Flow '{}' field 'match.ethernet' must be a map", flow.name_);
      return false;
    }
    if (!daqiri::detail::validate_yaml_mapping_keys(ethernet_node, {"src", "dst"},
                                                    "flow.match.ethernet")) {
      return false;
    }

    auto parse_address = [&](const char* key, bool& enabled,
                             std::array<uint8_t, 6>& address) {
      const YAML::Node address_node = ethernet_node[key];
      if (!address_node) { return true; }

      std::array<char, daqiri::kEthAddrLength> parsed = {};
      const std::string text = address_node.as<std::string>();
      if (daqiri::parse_eth_addr(&parsed, text) != daqiri::Status::SUCCESS) {
        DAQIRI_LOG_ERROR("Flow '{}' has invalid match.ethernet.{} address '{}'",
                         flow.name_, key, text);
        return false;
      }
      std::transform(parsed.begin(), parsed.end(), address.begin(),
                     [](char octet) { return static_cast<uint8_t>(octet); });
      enabled = true;
      return true;
    };

    if (!parse_address("src", flow.match_.ethernet_match_.match_src_,
                       flow.match_.ethernet_match_.src_) ||
        !parse_address("dst", flow.match_.ethernet_match_.match_dst_,
                       flow.match_.ethernet_match_.dst_)) {
      return false;
    }
    if (!flow.match_.ethernet_match_.match_src_ &&
        !flow.match_.ethernet_match_.match_dst_) {
      DAQIRI_LOG_ERROR("Flow '{}' Ethernet match requires 'src' and/or 'dst'",
                       flow.name_);
      return false;
    }
  }

  // eCPRI-over-Ethernet match: selected by the presence of a `match.ecpri` map.
  // Matches the eCPRI EtherType (0xAEFE) plus an optional common-header message
  // type and message identifier (pc_id/rtc_id). Detected before the UDP/IP and
  // flex-item paths because it is a distinct, mutually exclusive match class.
  if (match.IsDefined() && ecpri_node.IsDefined() && !ecpri_node.IsMap()) {
    DAQIRI_LOG_ERROR("Flow '{}' field 'match.ecpri' must be a map", flow.name_);
    return false;
  }
  if (match.IsDefined() && ecpri_node.IsDefined()) {
    if (!daqiri::detail::validate_yaml_mapping_keys(ecpri_node, {"msg_type", "pc_id", "rtc_id"},
                                                    "flow.match.ecpri")) {
      return false;
    }
    flow.match_.type_ = daqiri::FlowMatchType::ECPRI;
    if (ecpri_node["msg_type"]) {
      if (!daqiri::parse_u8_field(ecpri_node, "msg_type", &flow.match_.ecpri_match_.msg_type_)) {
        DAQIRI_LOG_ERROR("eCPRI flow '{}' has invalid msg_type", flow.name_);
        return false;
      }
      flow.match_.ecpri_match_.match_msg_type_ = true;
    }
    // pc_id (msg type 0/1) and rtc_id (msg type 2) name the same 16-bit field.
    const YAML::Node id_node = ecpri_node["pc_id"] ? ecpri_node["pc_id"] : ecpri_node["rtc_id"];
    if (id_node) {
      if (!daqiri::detail::parse_yaml_integer(id_node, flow.match_.ecpri_match_.id_)) {
        DAQIRI_LOG_ERROR("eCPRI flow '{}' has invalid pc_id/rtc_id", flow.name_);
        return false;
      }
      flow.match_.ecpri_match_.match_id_ = true;
    }
    if (flow.match_.ecpri_match_.match_id_ && !flow.match_.ecpri_match_.match_msg_type_) {
      DAQIRI_LOG_ERROR(
          "eCPRI flow '{}' matches pc_id/rtc_id but no msg_type; matching the eCPRI message "
          "identifier requires a msg_type",
          flow.name_);
      return false;
    }
    DAQIRI_LOG_INFO("Using eCPRI match: msg_type={} (matched={}), id={} (matched={})",
                    flow.match_.ecpri_match_.msg_type_, flow.match_.ecpri_match_.match_msg_type_,
                    flow.match_.ecpri_match_.id_, flow.match_.ecpri_match_.match_id_);
    return true;
  }

  flow.match_.udp_src_ = 0;
  if (match.IsDefined() && match["udp_src"] &&
      !daqiri::parse_u16_field(match, "udp_src", &flow.match_.udp_src_)) {
    DAQIRI_LOG_ERROR("Flow '{}' has invalid udp_src", flow.name_);
    return false;
  }

  flow.match_.udp_dst_ = 0;
  if (match.IsDefined() && match["udp_dst"] &&
      !daqiri::parse_u16_field(match, "udp_dst", &flow.match_.udp_dst_)) {
    DAQIRI_LOG_ERROR("Flow '{}' has invalid udp_dst", flow.name_);
    return false;
  }

  flow.match_.ipv4_len_ = 0;
  if (match.IsDefined() && match["ipv4_len"] &&
      !daqiri::parse_u16_field(match, "ipv4_len", &flow.match_.ipv4_len_)) {
    DAQIRI_LOG_ERROR("Flow '{}' has invalid ipv4_len", flow.name_);
    return false;
  }

  flow.match_.ipv4_src_ = INADDR_ANY;
  if (match.IsDefined() && match["ipv4_src"].IsDefined()) {
    std::string ipv4_src;
    try {
      ipv4_src = match["ipv4_src"].as<std::string>();
    } catch (const std::exception& e) {
      DAQIRI_LOG_ERROR("Flow '{}' has invalid ipv4_src: {}", flow.name_, e.what());
      return false;
    }
    if (inet_pton(AF_INET, ipv4_src.c_str(), &addr) != 1) {
      DAQIRI_LOG_ERROR("Error parsing ipv4_src : {}", ipv4_src);
      return false;
    } else {
      flow.match_.ipv4_src_ = addr.s_addr;
    }
  }

  flow.match_.ipv4_dst_ = INADDR_ANY;
  if (match.IsDefined() && match["ipv4_dst"].IsDefined()) {
    std::string ipv4_dst;
    try {
      ipv4_dst = match["ipv4_dst"].as<std::string>();
    } catch (const std::exception& e) {
      DAQIRI_LOG_ERROR("Flow '{}' has invalid ipv4_dst: {}", flow.name_, e.what());
      return false;
    }
    if (inet_pton(AF_INET, ipv4_dst.c_str(), &addr) != 1) {
      DAQIRI_LOG_ERROR("Error parsing ipv4_dst : {}", ipv4_dst);
      return false;
    } else {
      flow.match_.ipv4_dst_ = addr.s_addr;
    }
  }

  // if none of the normal match criteria are defined, use flex item match
  if (flow.match_.udp_src_ == 0 && flow.match_.udp_dst_ == 0 && flow.match_.ipv4_len_ == 0 &&
      flow.match_.ipv4_src_ == INADDR_ANY && flow.match_.ipv4_dst_ == INADDR_ANY &&
      match.IsDefined() && match["flex_item_id"]) {
    // No normal match criteria defined, use flex item match
    if (!daqiri::detail::parse_yaml_integer(match["flex_item_id"],
                                            flow.match_.flex_item_match_.flex_item_id_) ||
        !daqiri::detail::parse_yaml_integer(match["val"], flow.match_.flex_item_match_.val_) ||
        !daqiri::detail::parse_yaml_integer(match["mask"], flow.match_.flex_item_match_.mask_)) {
      DAQIRI_LOG_ERROR("Flow '{}' has invalid flex-item numeric fields", flow.name_);
      return false;
    }
    flow.match_.type_ = daqiri::FlowMatchType::FLEX_ITEM;
    DAQIRI_LOG_INFO("Using flex item match: flex_item_id={}, val={}, mask={}",
                       flow.match_.flex_item_match_.flex_item_id_,
                       flow.match_.flex_item_match_.val_,
                       flow.match_.flex_item_match_.mask_);
  } else if (match.IsDefined() && ethernet_node.IsDefined() && flow.match_.udp_src_ == 0 &&
             flow.match_.udp_dst_ == 0 &&
             flow.match_.ipv4_len_ == 0 && flow.match_.ipv4_src_ == INADDR_ANY &&
             flow.match_.ipv4_dst_ == INADDR_ANY) {
    flow.match_.type_ = daqiri::FlowMatchType::ETHERNET;
  }

  return true;
}

/**
 * @brief Parse flex item configuration from a YAML node.
 *
 * @param flex_item The YAML node containing the flex item configuration.
 * @param flex_item_config The FlexItemConfig object to populate.
 * @return true if parsing was successful, false otherwise.
 */
bool YAML::convert<daqiri::NetworkConfig>::parse_flex_item_config(
    const YAML::Node& flex_item, daqiri::FlexItemConfig& flex_item_config) {
  if (!daqiri::detail::validate_yaml_mapping_keys(
          flex_item, {"name", "id", "udp_dst_port", "offset"}, "flex item")) {
    return false;
  }
  try {
    flex_item_config.name_ = flex_item["name"].as<std::string>();
    if (!daqiri::detail::parse_yaml_integer(flex_item["id"], flex_item_config.id_) ||
        !daqiri::detail::parse_yaml_integer(flex_item["udp_dst_port"],
                                            flex_item_config.udp_dst_port_) ||
        !daqiri::detail::parse_yaml_integer(flex_item["offset"], flex_item_config.offset_)) {
      DAQIRI_LOG_ERROR("Flex-item numeric fields must be 16-bit unsigned integers");
      return false;
    }
    if ((flex_item_config.offset_ % 4) != 0 || flex_item_config.offset_ > 28) {
      DAQIRI_LOG_CRITICAL("Flex item offset (in bytes) must be a multiple of 4 and less than 28");
      return false;
    }
  } catch (const std::exception& e) {
    DAQIRI_LOG_ERROR("Error parsing FlexItemConfig: {}", e.what());
    return false;
  }
  return true;
}

/**
 * @brief Parse reorder configuration from a YAML node.
 *
 * @param reorder_item The YAML node containing the reorder configuration.
 * @param reorder_config The ReorderConfig object to populate.
 * @return true if parsing was successful, false otherwise.
 */
bool YAML::convert<daqiri::NetworkConfig>::parse_reorder_config(
    const YAML::Node& reorder_item, daqiri::ReorderConfig& reorder_config) {
  if (!daqiri::detail::validate_yaml_mapping_keys(
          reorder_item,
          {"name", "reorder_engine", "cyclic_sequence", "missing_action", "reorder_type",
           "memory_region", "payload_byte_offset", "packet_size", "flow_ids", "data_types",
           "method"},
          "reorder config")) {
    return false;
  }
  auto parse_bit_field = [](const YAML::Node& node,
                            const char* field_name,
                            daqiri::ReorderBitFieldConfig& field_cfg) -> bool {
    if (!node[field_name]) {
      DAQIRI_LOG_ERROR("Missing required bit field '{}'", field_name);
      return false;
    }

    try {
      const auto& bit_field = node[field_name];
      if (!daqiri::detail::validate_yaml_mapping_keys(bit_field, {"bit_offset", "bit_width"},
                                                      field_name)) {
        return false;
      }
      if (!daqiri::detail::parse_yaml_integer(bit_field["bit_offset"], field_cfg.bit_offset_) ||
          !daqiri::detail::parse_yaml_integer(bit_field["bit_width"], field_cfg.bit_width_)) {
        DAQIRI_LOG_ERROR("Bit-field offsets and widths must be unsigned integers");
        return false;
      }
    } catch (const std::exception& e) {
      DAQIRI_LOG_ERROR("Failed to parse bit field '{}': {}", field_name, e.what());
      return false;
    }

    if (field_cfg.bit_width_ < 1 || field_cfg.bit_width_ > 32) {
      DAQIRI_LOG_ERROR("Invalid bit_width {} for '{}'. Supported range is [1, 32]",
                       field_cfg.bit_width_,
                       field_name);
      return false;
    }

    return true;
  };

  auto pow2_u64 = [](uint8_t exponent, uint64_t* out) -> bool {
    if (exponent > 63) { return false; }
    *out = (1ULL << exponent);
    return true;
  };

  try {
    reorder_config.name_ = reorder_item["name"].as<std::string>();
    std::string missing_action;
    if (!daqiri::detail::parse_optional_yaml_scalar(
            reorder_item, "reorder_engine", std::string{"sw"}, reorder_config.reorder_engine_,
            "reorder config") ||
        !daqiri::detail::parse_optional_yaml_scalar(reorder_item, "cyclic_sequence", false,
                                                    reorder_config.cyclic_sequence_,
                                                    "reorder config") ||
        !daqiri::detail::parse_optional_yaml_scalar(reorder_item, "missing_action",
                                                    std::string{"passthrough"}, missing_action,
                                                    "reorder config")) {
      return false;
    }
    reorder_config.missing_action_ = daqiri::reorder_missing_action_from_string(missing_action);
    reorder_config.reorder_type_ = reorder_item["reorder_type"].as<std::string>();
    reorder_config.memory_region_ = reorder_item["memory_region"].as<std::string>();
    if (!daqiri::detail::parse_yaml_integer(reorder_item["payload_byte_offset"],
                                            reorder_config.payload_byte_offset_)) {
      DAQIRI_LOG_ERROR("payload_byte_offset must be a 32-bit unsigned integer");
      return false;
    }
    if (!daqiri::detail::parse_optional_yaml_integer(reorder_item, "packet_size", uint32_t{0},
                                                     reorder_config.packet_size_,
                                                     "reorder config")) {
      return false;
    }

    if (!reorder_item["flow_ids"] || !reorder_item["flow_ids"].IsSequence()) {
      DAQIRI_LOG_ERROR("Reorder config '{}' requires a non-empty flow_ids sequence",
                       reorder_config.name_);
      return false;
    }

    for (const auto& flow_id_node : reorder_item["flow_ids"]) {
      daqiri::FlowId flow_id = 0;
      if (!daqiri::detail::parse_yaml_integer(flow_id_node, flow_id)) {
        DAQIRI_LOG_ERROR("Reorder flow IDs must be 32-bit unsigned integers");
        return false;
      }
      reorder_config.flow_ids_.push_back(flow_id);
    }
    if (reorder_config.flow_ids_.empty()) {
      DAQIRI_LOG_ERROR("Reorder config '{}' requires at least one flow ID",
                       reorder_config.name_);
      return false;
    }
  } catch (const std::exception& e) {
    DAQIRI_LOG_ERROR("Error parsing ReorderConfig: {}", e.what());
    return false;
  }

  if (reorder_config.reorder_engine_ != "hw" && reorder_config.reorder_engine_ != "sw") {
    DAQIRI_LOG_ERROR(
        "Unsupported reorder_engine '{}' in reorder config '{}'. Valid values are 'hw' and 'sw'",
        reorder_config.reorder_engine_, reorder_config.name_);
    return false;
  }

  if (reorder_config.missing_action_ == daqiri::ReorderMissingAction::INVALID) {
    DAQIRI_LOG_ERROR(
        "Unsupported missing_action in reorder config '{}'. Valid values are 'drop' and "
        "'passthrough'",
        reorder_config.name_);
    return false;
  }

  if (reorder_config.reorder_type_ != "gpu" && reorder_config.reorder_type_ != "cpu") {
    DAQIRI_LOG_ERROR("Unsupported reorder_type '{}' in reorder config '{}'. Valid values are 'gpu' and 'cpu'",
                     reorder_config.reorder_type_,
                     reorder_config.name_);
    return false;
  }

  if (reorder_item["data_types"].IsDefined()) {
    const auto& data_types_node = reorder_item["data_types"];
    if (!data_types_node.IsMap()) {
      DAQIRI_LOG_ERROR("Reorder config '{}' data_types must be a map", reorder_config.name_);
      return false;
    }
    if (!daqiri::detail::validate_yaml_mapping_keys(
            data_types_node,
            {"input_type", "output_type", "endianness", "input", "output", "input_endianness"},
            "reorder config.data_types")) {
      return false;
    }

    const auto input_node =
        data_types_node["input_type"] ? data_types_node["input_type"] : data_types_node["input"];
    const auto output_node =
        data_types_node["output_type"] ? data_types_node["output_type"] : data_types_node["output"];
    if (!input_node || !output_node) {
      DAQIRI_LOG_ERROR(
          "Reorder config '{}' data_types requires input_type and output_type",
          reorder_config.name_);
      return false;
    }

    try {
      reorder_config.data_types_.input_type_ =
          daqiri::reorder_data_type_from_string(input_node.as<std::string>());
      reorder_config.data_types_.output_type_ =
          daqiri::reorder_data_type_from_string(output_node.as<std::string>());
      const auto endianness_node = data_types_node["endianness"]
                                       ? data_types_node["endianness"]
                                       : data_types_node["input_endianness"];
      if (endianness_node) {
        reorder_config.data_types_.input_endianness_ =
            daqiri::reorder_endianness_from_string(endianness_node.as<std::string>());
      }
    } catch (const std::exception& e) {
      DAQIRI_LOG_ERROR("Failed to parse data_types in reorder config '{}': {}",
                       reorder_config.name_,
                       e.what());
      return false;
    }

    if (!daqiri::is_reorder_input_data_type(reorder_config.data_types_.input_type_)) {
      DAQIRI_LOG_ERROR(
          "Invalid reorder input_type '{}' in config '{}'. Valid values: int4, int8, int16, int32",
          daqiri::reorder_data_type_to_string(reorder_config.data_types_.input_type_),
          reorder_config.name_);
      return false;
    }
    if (!daqiri::is_reorder_output_data_type(reorder_config.data_types_.output_type_)) {
      DAQIRI_LOG_ERROR(
          "Invalid reorder output_type '{}' in config '{}'. Valid values: fp16, bf16, fp32, fp64, int32, int8",
          daqiri::reorder_data_type_to_string(reorder_config.data_types_.output_type_),
          reorder_config.name_);
      return false;
    }
    if (reorder_config.data_types_.input_endianness_ == daqiri::ReorderEndianness::INVALID) {
      DAQIRI_LOG_ERROR(
          "Invalid reorder endianness '{}' in config '{}'. Valid values: host, network",
          daqiri::reorder_endianness_to_string(reorder_config.data_types_.input_endianness_),
          reorder_config.name_);
      return false;
    }

    reorder_config.data_types_.enabled_ = true;
  }

  if (!reorder_item["method"] || !reorder_item["method"].IsMap()) {
    DAQIRI_LOG_ERROR("Reorder config '{}' requires a method section", reorder_config.name_);
    return false;
  }

  const auto& method_node = reorder_item["method"];
  if (!daqiri::detail::validate_yaml_mapping_keys(
          method_node, {"seq_batch_number", "seq_packets_per_batch"}, "reorder config.method")) {
    return false;
  }
  const bool has_seq_batch_number = method_node["seq_batch_number"].IsDefined();
  const bool has_seq_packets_per_batch = method_node["seq_packets_per_batch"].IsDefined();
  if (has_seq_batch_number == has_seq_packets_per_batch) {
    DAQIRI_LOG_ERROR(
        "Reorder config '{}' must define exactly one method: seq_batch_number or "
        "seq_packets_per_batch",
        reorder_config.name_);
    return false;
  }

  if (has_seq_batch_number) {
    const auto& seq_batch_node = method_node["seq_batch_number"];
    if (!daqiri::detail::validate_yaml_mapping_keys(seq_batch_node,
                                                    {"sequence_number", "batch_number"},
                                                    "reorder config.method.seq_batch_number")) {
      return false;
    }
    reorder_config.method_ = daqiri::ReorderMethod::SEQ_BATCH_NUMBER;

    if (!parse_bit_field(seq_batch_node, "sequence_number", reorder_config.seq_batch_number_.sequence_number_)) {
      return false;
    }
    if (!parse_bit_field(seq_batch_node, "batch_number", reorder_config.seq_batch_number_.batch_number_)) {
      return false;
    }

    uint64_t total_sequence_numbers = 0;
    uint64_t total_batches = 0;
    if (!pow2_u64(reorder_config.seq_batch_number_.sequence_number_.bit_width_, &total_sequence_numbers)
        || !pow2_u64(reorder_config.seq_batch_number_.batch_number_.bit_width_, &total_batches)) {
      DAQIRI_LOG_ERROR("Bit width too large in reorder config '{}'", reorder_config.name_);
      return false;
    }

    if (total_batches == 0 || (total_sequence_numbers % total_batches) != 0) {
      DAQIRI_LOG_ERROR(
          "Derived packets_per_batch is not integral in reorder config '{}' "
          "(seq_bits={}, batch_bits={})",
          reorder_config.name_,
          reorder_config.seq_batch_number_.sequence_number_.bit_width_,
          reorder_config.seq_batch_number_.batch_number_.bit_width_);
      return false;
    }

    const uint64_t derived_packets_per_batch = total_sequence_numbers / total_batches;
    if (derived_packets_per_batch == 0
        || derived_packets_per_batch > std::numeric_limits<uint32_t>::max()) {
      DAQIRI_LOG_ERROR("Derived packets_per_batch is out of range in reorder config '{}'",
                       reorder_config.name_);
      return false;
    }
    reorder_config.seq_batch_number_.packets_per_batch_ =
        static_cast<uint32_t>(derived_packets_per_batch);
  } else {
    const auto& seq_ppb_node = method_node["seq_packets_per_batch"];
    if (!daqiri::detail::validate_yaml_mapping_keys(
            seq_ppb_node, {"sequence_number", "packets_per_batch"},
            "reorder config.method.seq_packets_per_batch")) {
      return false;
    }
    reorder_config.method_ = daqiri::ReorderMethod::SEQ_PACKETS_PER_BATCH;

    if (!parse_bit_field(seq_ppb_node, "sequence_number", reorder_config.seq_packets_per_batch_.sequence_number_)) {
      return false;
    }

    try {
      if (!daqiri::detail::parse_yaml_integer(
              seq_ppb_node["packets_per_batch"],
              reorder_config.seq_packets_per_batch_.packets_per_batch_)) {
        DAQIRI_LOG_ERROR("packets_per_batch must be a 32-bit unsigned integer");
        return false;
      }
    } catch (const std::exception& e) {
      DAQIRI_LOG_ERROR("Failed to parse packets_per_batch in reorder config '{}': {}",
                       reorder_config.name_,
                       e.what());
      return false;
    }

    if (reorder_config.seq_packets_per_batch_.packets_per_batch_ == 0) {
      DAQIRI_LOG_ERROR("packets_per_batch must be > 0 in reorder config '{}'",
                       reorder_config.name_);
      return false;
    }

    uint64_t total_sequence_numbers = 0;
    if (!pow2_u64(reorder_config.seq_packets_per_batch_.sequence_number_.bit_width_,
                  &total_sequence_numbers)) {
      DAQIRI_LOG_ERROR("Bit width too large in reorder config '{}'", reorder_config.name_);
      return false;
    }

    if ((total_sequence_numbers
         % static_cast<uint64_t>(reorder_config.seq_packets_per_batch_.packets_per_batch_)) != 0) {
      DAQIRI_LOG_ERROR(
          "2^seq_bits must be divisible by packets_per_batch in reorder config '{}' "
          "(seq_bits={}, packets_per_batch={})",
          reorder_config.name_,
          reorder_config.seq_packets_per_batch_.sequence_number_.bit_width_,
          reorder_config.seq_packets_per_batch_.packets_per_batch_);
      return false;
    }
  }

  return true;
}

/**
 * @brief Parse memory region configuration from a YAML node.
 *
 * @param mr The YAML node containing the memory region configuration.
 * @param tmr The MemoryRegionConfig object to populate.
 * @return true if parsing was successful, false otherwise.
 */
bool YAML::convert<daqiri::NetworkConfig>::parse_memory_region_config(
    const YAML::Node& mr, daqiri::MemoryRegionConfig& tmr) {
  if (!daqiri::detail::validate_yaml_mapping_keys(
          mr, {"name", "kind", "affinity", "access", "num_bufs", "buf_size", "owned", "zero_init"},
          "memory region")) {
    return false;
  }
  try {
    tmr.name_ = mr["name"].as<std::string>();
    if (!mr["kind"].IsScalar() || mr["kind"].Tag() == "tag:yaml.org,2002:null") {
      DAQIRI_LOG_ERROR(
          "Memory-region kind must be a string; quote kind: \"null\" for discard regions");
      return false;
    }
    tmr.kind_ =
        daqiri::GetMemoryKindFromString(mr["kind"].template as<std::string>());
    if (tmr.name_.empty()) {
      DAQIRI_LOG_ERROR("Memory-region name must not be empty");
      return false;
    }
    if (tmr.kind_ == daqiri::MemoryKind::INVALID) {
      DAQIRI_LOG_ERROR(
          "Invalid memory-region kind; valid values are huge, device, host_pinned, host, and null");
      return false;
    }
    bool zero_init = false;
    if (!daqiri::detail::parse_optional_yaml_scalar(mr, "zero_init", false, zero_init,
                                                    "memory region")) {
      return false;
    }
    if (zero_init && tmr.kind_ != daqiri::MemoryKind::DEVICE) {
      DAQIRI_LOG_ERROR("Memory-region zero_init requires device memory");
      return false;
    }
    if (tmr.kind_ == daqiri::MemoryKind::NULL_MR) {
      for (const char* field : {"num_bufs", "affinity", "access"}) {
        if (mr[field].IsDefined()) {
          DAQIRI_LOG_WARN("Null memory region '{}' ignores {}", tmr.name_, field);
        }
      }
      uint32_t buf_size = 0;
      if (mr["buf_size"].IsDefined() &&
          !daqiri::detail::parse_yaml_integer(mr["buf_size"], buf_size)) {
        DAQIRI_LOG_ERROR("Null memory-region buf_size must be a 32-bit unsigned integer");
        return false;
      }
      tmr.buf_size_ = buf_size;
      tmr.num_bufs_ = tmr.adj_size_ = tmr.ttl_size_ = 0;
      tmr.affinity_ = 0;
      tmr.access_ = 0;
      tmr.owned_ = true;
      return true;
    }
    if (!daqiri::detail::parse_yaml_integer(mr["buf_size"], tmr.buf_size_) ||
        !daqiri::detail::parse_yaml_integer(mr["num_bufs"], tmr.num_bufs_) ||
        !daqiri::detail::parse_yaml_integer(mr["affinity"], tmr.affinity_)) {
      DAQIRI_LOG_ERROR("Memory-region sizes and affinity are out of range");
      return false;
    }
    if (tmr.buf_size_ == 0 || tmr.num_bufs_ == 0) {
      DAQIRI_LOG_ERROR("Memory-region buf_size and num_bufs must be greater than zero");
      return false;
    }
    if (mr["access"].IsDefined()) {
      if (!mr["access"].IsSequence()) {
        DAQIRI_LOG_ERROR("Memory-region access must be a sequence");
        return false;
      }
      tmr.access_ = 0;
      std::unordered_set<std::string> seen_access;
      for (const auto& access_node : mr["access"]) {
        const std::string access = access_node.as<std::string>();
        if (!seen_access.insert(access).second) {
          DAQIRI_LOG_ERROR("Duplicate memory-region access value '{}'", access);
          return false;
        }
        if (access == "local") {
          tmr.access_ |= daqiri::MEM_ACCESS_LOCAL;
        } else if (access == "rdma_write") {
          tmr.access_ |= daqiri::MEM_ACCESS_RDMA_WRITE;
        } else if (access == "rdma_read") {
          tmr.access_ |= daqiri::MEM_ACCESS_RDMA_READ;
        } else if (access == "relaxed_ordering") {
          tmr.access_ |= daqiri::MEM_ACCESS_RELAXED_ORDERING;
        } else {
          DAQIRI_LOG_ERROR("Unknown memory-region access value '{}'", access);
          return false;
        }
      }
    } else {
      tmr.access_ = daqiri::MEM_ACCESS_LOCAL;
    }
    if (!daqiri::detail::parse_optional_yaml_scalar(mr, "owned", true, tmr.owned_,
                                                    "memory region")) {
      return false;
    }
    if (zero_init) {
      if (!tmr.owned_) {
        DAQIRI_LOG_ERROR("Memory-region zero_init requires DAQIRI-owned storage");
        return false;
      }
      tmr.access_ |= daqiri::MEM_INIT_ZERO;
    }
  } catch (const std::exception& e) {
    DAQIRI_LOG_ERROR("Error parsing MemoryRegionConfig: {}", e.what());
    return false;
  }
  return true;
}

namespace {

struct ParsedEndpointAddress {
  daqiri::SocketProtocol protocol = daqiri::SocketProtocol::INVALID;
  std::string host;
  uint16_t port = 0;
};

constexpr const char* kRoceEngineIbverbs = "ibverbs";

daqiri::SocketProtocol protocol_from_endpoint_scheme(const std::string& scheme) {
  if (scheme == "tcp") { return daqiri::SocketProtocol::TCP; }
  if (scheme == "udp") { return daqiri::SocketProtocol::UDP; }
  if (scheme == "rdma" || scheme == "roce") { return daqiri::SocketProtocol::ROCE; }
  return daqiri::SocketProtocol::INVALID;
}

std::string endpoint_scheme_from_protocol(daqiri::SocketProtocol protocol) {
  switch (protocol) {
    case daqiri::SocketProtocol::TCP:
      return "tcp";
    case daqiri::SocketProtocol::UDP:
      return "udp";
    case daqiri::SocketProtocol::ROCE:
      return "roce";
    default:
      return "";
  }
}

bool parse_endpoint_query(const std::string& query,
                          daqiri::SocketProtocol protocol,
                          const char* field_name) {
  if (query.empty()) { return true; }
  if (protocol != daqiri::SocketProtocol::ROCE) {
    DAQIRI_LOG_ERROR("{} query parameters are only supported for RoCE endpoints",
                     field_name);
    return false;
  }

  size_t start = 0;
  while (start <= query.size()) {
    const auto sep = query.find('&', start);
    const std::string item =
        query.substr(start, sep == std::string::npos ? std::string::npos : sep - start);
    const auto eq = item.find('=');
    if (eq == std::string::npos || eq == 0 || eq + 1 >= item.size()) {
      DAQIRI_LOG_ERROR("{} has invalid query parameter '{}'", field_name, item);
      return false;
    }

    const std::string key = item.substr(0, eq);
    const std::string value = item.substr(eq + 1);
    if (key != "engine") {
      DAQIRI_LOG_ERROR("{} only supports the 'engine' query parameter", field_name);
      return false;
    }
    if (value != kRoceEngineIbverbs) {
      DAQIRI_LOG_ERROR("{} engine '{}' is not supported. Valid value: {}",
                       field_name,
                       value,
                       kRoceEngineIbverbs);
      return false;
    }

    if (sep == std::string::npos) { break; }
    start = sep + 1;
  }

  return true;
}

bool parse_endpoint_addr(const std::string& value, const char* field_name,
                         bool allow_missing_roce_port, ParsedEndpointAddress& parsed,
                         bool allow_deferred_port) {
  const auto scheme_end = value.find("://");
  if (scheme_end == std::string::npos || scheme_end == 0) {
    DAQIRI_LOG_ERROR("{} must use '<scheme>://<ipv4>[:<port>]'", field_name);
    return false;
  }

  const std::string scheme = value.substr(0, scheme_end);
  parsed.protocol = protocol_from_endpoint_scheme(scheme);
  if (parsed.protocol == daqiri::SocketProtocol::INVALID) {
    DAQIRI_LOG_ERROR("Invalid scheme '{}' in {}. Valid schemes: tcp, udp, roce",
                     scheme,
                     field_name);
    return false;
  }

  const std::string endpoint = value.substr(scheme_end + 3);
  const auto query_sep = endpoint.find('?');
  const std::string authority = endpoint.substr(0, query_sep);
  const std::string query =
      query_sep == std::string::npos ? "" : endpoint.substr(query_sep + 1);
  if (!parse_endpoint_query(query, parsed.protocol, field_name)) { return false; }

  if (authority.empty() || authority.find('/') != std::string::npos) {
    DAQIRI_LOG_ERROR("{} must use '<scheme>://<ipv4>[:<port>]'", field_name);
    return false;
  }

  const auto port_sep = authority.rfind(':');
  if (port_sep == std::string::npos) {
    if (allow_deferred_port ||
        (allow_missing_roce_port && parsed.protocol == daqiri::SocketProtocol::ROCE)) {
      parsed.host = authority;
    } else {
      DAQIRI_LOG_ERROR("{} must include an IPv4 address and port", field_name);
      return false;
    }
  } else {
    if (port_sep == 0 || port_sep + 1 >= authority.size()) {
      DAQIRI_LOG_ERROR("{} must include an IPv4 address and port", field_name);
      return false;
    }

    parsed.host = authority.substr(0, port_sep);
    const std::string port_str = authority.substr(port_sep + 1);
    uint32_t port = 0;
    const auto parse_result =
        std::from_chars(port_str.data(), port_str.data() + port_str.size(), port);
    if (parse_result.ec != std::errc{} || parse_result.ptr != port_str.data() + port_str.size()) {
      DAQIRI_LOG_ERROR("{} port '{}' is not a valid integer", field_name, port_str);
      return false;
    }
    if (port > std::numeric_limits<uint16_t>::max() ||
        (port == 0 && !allow_deferred_port &&
         !(allow_missing_roce_port && parsed.protocol == daqiri::SocketProtocol::ROCE))) {
      DAQIRI_LOG_ERROR("{} port '{}' is out of range", field_name, port_str);
      return false;
    }
    parsed.port = static_cast<uint16_t>(port);
  }

  struct in_addr ipv4 {};
  if (inet_pton(AF_INET, parsed.host.c_str(), &ipv4) != 1) {
    DAQIRI_LOG_ERROR("{} host '{}' is not a valid IPv4 address", field_name, parsed.host);
    return false;
  }

  return true;
}

bool apply_endpoint_addr(const std::string& value, const char* field_name,
                         bool allow_missing_roce_port, daqiri::SocketProtocol& protocol,
                         std::string& ip, uint16_t& port, bool allow_deferred_port = false) {
  ParsedEndpointAddress parsed;
  if (!parse_endpoint_addr(value, field_name, allow_missing_roce_port, parsed,
                           allow_deferred_port)) {
    return false;
  }

  if (protocol == daqiri::SocketProtocol::INVALID) {
    protocol = parsed.protocol;
  } else if (protocol != parsed.protocol) {
    DAQIRI_LOG_ERROR("{} scheme '{}' conflicts with inferred protocol '{}'",
                     field_name,
                     value.substr(0, value.find("://")),
                     daqiri::socket_protocol_to_string(protocol));
    return false;
  }

  ip = parsed.host;
  port = parsed.port;
  return true;
}

std::string make_endpoint_addr(daqiri::SocketProtocol protocol,
                               const std::string& ip,
                               uint16_t port) {
  const std::string scheme = endpoint_scheme_from_protocol(protocol);
  if (scheme.empty() || ip.empty()) { return ""; }
  if (protocol == daqiri::SocketProtocol::ROCE && port == 0) {
    return scheme + "://" + ip;
  }
  if (port == 0) { return ""; }
  return scheme + "://" + ip + ":" + std::to_string(port);
}

}  // namespace

bool YAML::convert<daqiri::NetworkConfig>::parse_socket_config(
    const YAML::Node& socket_item,
    daqiri::SocketConfig& socket_cfg,
    daqiri::SocketProtocol& protocol) {
  if (!daqiri::detail::validate_yaml_mapping_keys(
          socket_item,
          {"mode", "local_addr", "remote_addr", "max_payload_size", "max_burst_interval_ms",
           "min_ipg_ns", "retry_connect_s", "local_ip", "local_port", "remote_ip", "remote_port"},
          "socket_config")) {
    return false;
  }
  try {
    socket_cfg.mode_ = daqiri::GetSocketModeFromString(
        socket_item["mode"].template as<std::string>());
    if (socket_cfg.mode_ == daqiri::SocketMode::INVALID) {
      DAQIRI_LOG_ERROR("Invalid socket mode '{}'. Valid values: client, server, deferred",
                       socket_item["mode"].template as<std::string>());
      return false;
    }

    if (!daqiri::detail::parse_optional_yaml_scalar(socket_item, "local_addr", std::string{},
                                                    socket_cfg.local_addr_, "socket_config") ||
        !daqiri::detail::parse_optional_yaml_scalar(socket_item, "remote_addr", std::string{},
                                                    socket_cfg.remote_addr_, "socket_config")) {
      return false;
    }
    const bool has_local_addr = !socket_cfg.local_addr_.empty();
    const bool deferred = socket_cfg.mode_ == daqiri::SocketMode::DEFERRED;
    if (deferred && !has_local_addr) {
      DAQIRI_LOG_ERROR("Deferred sockets require socket_config.local_addr with a TCP or UDP URI");
      return false;
    }
    const bool has_remote_addr = !socket_cfg.remote_addr_.empty();
    const bool has_legacy_local = socket_item["local_ip"].IsDefined() ||
                                  socket_item["local_port"].IsDefined();
    const bool has_legacy_remote = socket_item["remote_ip"].IsDefined() ||
                                   socket_item["remote_port"].IsDefined();

    if (has_local_addr && has_legacy_local) {
      DAQIRI_LOG_ERROR(
          "socket_config.local_addr cannot be combined with local_ip/local_port");
      return false;
    }
    if (has_remote_addr && has_legacy_remote) {
      DAQIRI_LOG_ERROR(
          "socket_config.remote_addr cannot be combined with remote_ip/remote_port");
      return false;
    }

    if (!daqiri::detail::parse_optional_yaml_scalar(socket_item, "local_ip", std::string{},
                                                    socket_cfg.local_ip_, "socket_config") ||
        !daqiri::detail::parse_optional_yaml_scalar(socket_item, "remote_ip", std::string{},
                                                    socket_cfg.remote_ip_, "socket_config")) {
      return false;
    }
    if (!daqiri::detail::parse_optional_yaml_integer(socket_item, "local_port", uint16_t{0},
                                                     socket_cfg.local_port_, "socket_config") ||
        !daqiri::detail::parse_optional_yaml_integer(socket_item, "remote_port", uint16_t{0},
                                                     socket_cfg.remote_port_, "socket_config")) {
      return false;
    }

    if (has_local_addr &&
        !apply_endpoint_addr(socket_cfg.local_addr_, "socket_config.local_addr",
                             socket_cfg.mode_ == daqiri::SocketMode::CLIENT, protocol,
                             socket_cfg.local_ip_, socket_cfg.local_port_, deferred)) {
      return false;
    }
    if (has_remote_addr &&
        !apply_endpoint_addr(socket_cfg.remote_addr_,
                             "socket_config.remote_addr",
                             false,
                             protocol,
                             socket_cfg.remote_ip_,
                             socket_cfg.remote_port_)) {
      return false;
    }

    if (protocol == daqiri::SocketProtocol::INVALID) {
      DAQIRI_LOG_ERROR(
          "Socket configs must set protocol or use local_addr/remote_addr URI "
          "schemes");
      return false;
    }

    if (!has_local_addr) {
      socket_cfg.local_addr_ = make_endpoint_addr(
          protocol, socket_cfg.local_ip_, socket_cfg.local_port_);
    }
    if (!has_remote_addr) {
      socket_cfg.remote_addr_ = make_endpoint_addr(
          protocol, socket_cfg.remote_ip_, socket_cfg.remote_port_);
    }

    if (!daqiri::detail::parse_optional_yaml_integer(socket_item, "max_payload_size", uint16_t{0},
                                                     socket_cfg.max_payload_size_,
                                                     "socket_config") ||
        !daqiri::detail::parse_optional_yaml_integer(socket_item, "max_burst_interval_ms",
                                                     uint64_t{0}, socket_cfg.max_burst_interval_ms_,
                                                     "socket_config") ||
        !daqiri::detail::parse_optional_yaml_integer(socket_item, "min_ipg_ns", uint32_t{0},
                                                     socket_cfg.min_ipg_ns_, "socket_config") ||
        !daqiri::detail::parse_optional_yaml_integer(socket_item, "retry_connect_s", int32_t{1},
                                                     socket_cfg.retry_connect_s_,
                                                     "socket_config")) {
      return false;
    }
    if (socket_item["max_payload_size"].IsDefined() && socket_cfg.max_payload_size_ == 0) {
      DAQIRI_LOG_ERROR("socket_config.max_payload_size must be greater than zero");
      return false;
    }
    if (socket_cfg.retry_connect_s_ < 0) {
      DAQIRI_LOG_ERROR("socket_config.retry_connect_s must not be negative");
      return false;
    }

    const bool roce_client = socket_cfg.mode_ == daqiri::SocketMode::CLIENT &&
                             protocol == daqiri::SocketProtocol::ROCE;
    if (roce_client && (has_remote_addr || has_legacy_remote)) {
      DAQIRI_LOG_ERROR("RoCE client peer endpoints belong in application config, "
                       "not socket_config.remote_addr");
      return false;
    }

    if (deferred) {
      if ((protocol != daqiri::SocketProtocol::UDP && protocol != daqiri::SocketProtocol::TCP) ||
          socket_cfg.local_port_ != 0 ||
          (protocol == daqiri::SocketProtocol::TCP && (has_remote_addr || has_legacy_remote))) {
        DAQIRI_LOG_ERROR(
            "Deferred socket profiles require a portless TCP or UDP local address; "
            "only UDP supports a configured remote peer");
        return false;
      }
    } else if (socket_cfg.mode_ == daqiri::SocketMode::SERVER) {
      if (socket_cfg.local_ip_.empty()) {
        DAQIRI_LOG_ERROR("socket_config.local_addr is required for server mode");
        return false;
      }
      if (socket_cfg.local_port_ == 0) {
        DAQIRI_LOG_ERROR("socket_config.local_addr must include a non-zero port");
        return false;
      }
    } else if (roce_client) {
      if (socket_cfg.local_ip_.empty()) {
        DAQIRI_LOG_ERROR("socket_config.local_addr is required for RoCE client mode");
        return false;
      }
    } else {
      if (socket_cfg.remote_ip_.empty()) {
        DAQIRI_LOG_ERROR("socket_config.remote_addr is required for client mode");
        return false;
      }
      if (socket_cfg.remote_port_ == 0) {
        DAQIRI_LOG_ERROR("socket_config.remote_addr must include a non-zero port");
        return false;
      }
    }
  } catch (const std::exception& e) {
    DAQIRI_LOG_ERROR("Error parsing SocketConfig: {}", e.what());
    return false;
  }
  return true;
}

bool YAML::convert<daqiri::NetworkConfig>::parse_roce_config(
    const YAML::Node& roce_item, daqiri::RoCEConfig& roce_cfg) {
  if (!daqiri::detail::validate_yaml_mapping_keys(roce_item, {"transport_mode"}, "roce_config")) {
    return false;
  }
  try {
    roce_cfg.transport_mode_ = daqiri::GetRDMATransportModeFromString(
        roce_item["transport_mode"].template as<std::string>());
    if (roce_cfg.transport_mode_ == daqiri::RDMATransportMode::INVALID) {
      DAQIRI_LOG_ERROR("Invalid roce_config.transport_mode '{}'. Valid values: RC, UC, UD",
                       roce_item["transport_mode"].template as<std::string>());
      return false;
    }
  } catch (const std::exception& e) {
    DAQIRI_LOG_ERROR("Error parsing RoCEConfig: {}", e.what());
    return false;
  }
  return true;
}

/**
 * @brief Parse common queue configuration from a YAML node.
 *
 * @param q_item The YAML node containing the queue configuration.
 * @param common The CommonQueueConfig object to populate.
 * @param parse_memory_regions True if memory regions should be parsed, false otherwise.
 * @return true if parsing was successful, false otherwise.
 */
bool parse_common_queue_config(const YAML::Node& q_item, daqiri::CommonQueueConfig& common,
                               bool parse_memory_regions, bool require_worker_fields = true) {
  try {
    common.name_ = q_item["name"].as<std::string>();
    uint16_t queue_id = 0;
    if (!daqiri::detail::parse_yaml_integer(q_item["id"], queue_id)) {
      DAQIRI_LOG_ERROR("Queue ID must be a 16-bit unsigned integer");
      return false;
    }
    common.id_ = queue_id;
    if (require_worker_fields) {
      if (!q_item["cpu_core"].IsDefined() || !q_item["batch_size"].IsDefined()) {
        DAQIRI_LOG_ERROR("Queue '{}' requires cpu_core and batch_size in indirect mode",
                         common.name_);
        return false;
      }
      int32_t cpu_core = 0;
      if (!daqiri::detail::parse_yaml_integer(q_item["cpu_core"], cpu_core)) {
        DAQIRI_LOG_ERROR("Queue '{}' cpu_core must be a 32-bit integer", common.name_);
        return false;
      }
      if (cpu_core < -1) {
        DAQIRI_LOG_ERROR("Queue '{}' cpu_core must be -1 or a non-negative CPU index",
                         common.name_);
        return false;
      }
      common.cpu_core_ = std::to_string(cpu_core);
      if (!daqiri::detail::parse_yaml_integer(q_item["batch_size"], common.batch_size_)) {
        DAQIRI_LOG_ERROR("Queue '{}' batch_size is out of range", common.name_);
        return false;
      }
      if (common.batch_size_ <= 0) {
        DAQIRI_LOG_ERROR("Queue '{}' batch_size must be greater than zero", common.name_);
        return false;
      }
    } else {
      common.cpu_core_.clear();
      common.batch_size_ = 0;
    }
    common.extra_queue_config_ = nullptr;
    if (q_item["memory_regions"].IsDefined()) {
      const auto& mrs = q_item["memory_regions"];
      if (!mrs.IsSequence() || mrs.size() == 0) {
        DAQIRI_LOG_ERROR("Queue '{}' memory_regions must be a non-empty sequence", common.name_);
        return false;
      }
      if (!parse_memory_regions) {
        DAQIRI_LOG_WARN("Memory regions in queue section not used in RoCE engine for queue: {}",
          common.name_);
      }
      else {
        common.mrs_.reserve(mrs.size());
        for (const auto& mr : mrs) {
          common.mrs_.push_back(mr.as<std::string>());
        }
      }
    }
  } catch (const std::exception& e) {
    DAQIRI_LOG_ERROR("Error parsing CommonQueueConfig: {}", e.what());
    return false;
  }
  if (parse_memory_regions && common.mrs_.empty()) {
    DAQIRI_LOG_ERROR("No memory regions defined for queue: {}", common.name_);
    return false;
  }
  return true;
}

/**
 * @brief Parse common RX queue configuration from a YAML node.
 *
 * @param q_item The YAML node containing the RX queue configuration.
 * @param q The RxQueueConfig object to populate.
 * @return true if parsing was successful, false otherwise.
 */
bool YAML::convert<daqiri::NetworkConfig>::parse_rx_queue_common_config(
    const YAML::Node& q_item, daqiri::RxQueueConfig& q,
    bool parse_memory_regions) {
  if (!parse_common_queue_config(q_item, q.common_, parse_memory_regions)) { return false; }
  return true;
}

/**
 * @brief Parse RX queue configuration from a YAML node.
 *
 * @param q_item The YAML node containing the RX queue configuration.
 * @param engine_type The engine type.
 * @param q The RxQueueConfig object to populate.
 * @param parse_memory_regions True if memory regions should be parsed, false otherwise.
 * @return true if parsing was successful, false otherwise.
 */
bool YAML::convert<daqiri::NetworkConfig>::parse_rx_queue_config(
    const YAML::Node& q_item, const daqiri::EngineType& engine_type,
    daqiri::RxQueueConfig& q, bool parse_memory_regions) {
  if (!daqiri::detail::validate_yaml_mapping_keys(
          q_item,
          {"name", "id", "poll_mode", "cpu_core", "batch_size", "memory_regions", "timeout_us",
           "cqe_compression"},
          "RX queue")) {
    return false;
  }
  try {
    daqiri::EngineType _engine_type = engine_type;
    if (engine_type == daqiri::EngineType::DEFAULT) {
      _engine_type = daqiri::EngineFactory::get_default_engine_type();
    }

    if (q_item["poll_mode"].IsDefined()) {
      q.poll_mode_ = daqiri::queue_poll_mode_from_string(q_item["poll_mode"].as<std::string>());
      if (q.poll_mode_ == daqiri::QueuePollMode::INVALID) {
        DAQIRI_LOG_ERROR("Invalid RX poll_mode '{}'; valid values are indirect and direct",
                         q_item["poll_mode"].as<std::string>());
        return false;
      }
    }

    if (!daqiri::detail::parse_optional_yaml_scalar(q_item, "cqe_compression", false,
                                                    q.cqe_compression_, "RX queue")) {
      return false;
    }
    if (q.cqe_compression_ && _engine_type != daqiri::EngineType::IBVERBS) {
      DAQIRI_LOG_ERROR(
          "RX cqe_compression is supported only by the raw ibverbs engine; configured engine "
          "is {}",
          daqiri::engine_type_to_string(_engine_type));
      return false;
    }

    if (q.poll_mode_ == daqiri::QueuePollMode::DIRECT) {
      if (_engine_type != daqiri::EngineType::IBVERBS && _engine_type != daqiri::EngineType::RDMA) {
        DAQIRI_LOG_WARN(
            "RX poll_mode direct is supported only by the raw ibverbs and RDMA engines; "
            "configured engine is {}",
            daqiri::engine_type_to_string(_engine_type));
        return false;
      }
      bool forbidden_field = false;
      for (const char* field : {"cpu_core", "batch_size", "timeout_us"}) {
        if (q_item[field].IsDefined()) {
          DAQIRI_LOG_WARN("RX queue '{}' must omit {} when poll_mode is direct",
                          q_item["name"].as<std::string>(), field);
          forbidden_field = true;
        }
      }
      if (forbidden_field) {
        return false;
      }
    }

    if (!parse_common_queue_config(q_item, q.common_, parse_memory_regions,
                                   q.poll_mode_ == daqiri::QueuePollMode::INDIRECT)) {
      return false;
    }
  } catch (const std::exception& e) {
    DAQIRI_LOG_ERROR("Error parsing RxQueueConfig: {}", e.what());
    return false;
  }
  return true;
}

/**
 * @brief Parse common TX queue configuration from a YAML node.
 *
 * @param q_item The YAML node containing the TX queue configuration.
 * @param q The TxQueueConfig object to populate.
 * @return true if parsing was successful, false otherwise.
 */
bool YAML::convert<daqiri::NetworkConfig>::parse_tx_queue_common_config(
    const YAML::Node& q_item, daqiri::TxQueueConfig& q, bool parse_memory_regions,
    bool require_worker_fields) {
  if (!parse_common_queue_config(q_item, q.common_, parse_memory_regions, require_worker_fields)) {
    return false;
  }
  try {
    if (q_item["offloads"].IsDefined()) {
      const auto& offload = q_item["offloads"];
      if (!offload.IsSequence()) {
        DAQIRI_LOG_ERROR("TX queue offloads must be a sequence");
        return false;
      }
      std::unordered_set<std::string> seen;
      q.common_.offloads_.reserve(offload.size());
      for (const auto& off : offload) {
        const std::string value = off.as<std::string>();
        if (value != "tx_eth_src") {
          DAQIRI_LOG_ERROR("Unknown TX queue offload '{}'", value);
          return false;
        }
        if (!seen.insert(value).second) {
          DAQIRI_LOG_ERROR("Duplicate TX queue offload '{}'", value);
          return false;
        }
        q.common_.offloads_.push_back(value);
      }
    }
    // Optional per-queue packet-pacing rate in Mbps (0/absent = pacing off).
    if (q_item["pacing_mbps"].IsDefined()) {
      if (!daqiri::detail::parse_yaml_integer(q_item["pacing_mbps"], q.pacing_mbps_)) {
        DAQIRI_LOG_ERROR("TX queue pacing_mbps is out of range");
        return false;
      }
    }
    if (q_item["buffer_mode"].IsDefined()) {
      const auto mode = q_item["buffer_mode"].as<std::string>();
      if (mode == "shared")
        q.buffer_mode_ = daqiri::TxBufferMode::SHARED;
      else if (mode == "cyclic")
        q.buffer_mode_ = daqiri::TxBufferMode::CYCLIC;
      else {
        DAQIRI_LOG_ERROR("Invalid TX buffer_mode '{}'", mode);
        return false;
      }
    }
    if (!daqiri::detail::parse_optional_yaml_integer(q_item, "max_inflight_sends", uint32_t{0},
                                                     q.max_inflight_sends_, "TX queue"))
      return false;
    uint64_t ignored_timeout_us = 0;
    if (!daqiri::detail::parse_optional_yaml_integer(q_item, "timeout_us", uint64_t{0},
                                                     ignored_timeout_us, "TX queue")) {
      return false;
    }
  } catch (const std::exception& e) {
    DAQIRI_LOG_ERROR("Error parsing TxQueueConfig: {}", e.what());
    return false;
  }
  return true;
}

/**
 * @brief Parse TX queue configuration from a YAML node.
 *
 * @param q_item The YAML node containing the TX queue configuration.
 * @param engine_type The engine type.
 * @param q The TxQueueConfig object to populate.
 * @return true if parsing was successful, false otherwise.
 */
bool YAML::convert<daqiri::NetworkConfig>::parse_tx_queue_config(
    const YAML::Node& q_item, const daqiri::EngineType& engine_type,
    daqiri::TxQueueConfig& q, bool parse_memory_regions) {
  if (!daqiri::detail::validate_yaml_mapping_keys(
          q_item,
          {"name", "id", "poll_mode", "cpu_core", "batch_size", "memory_regions", "offloads",
           "pacing_mbps", "timeout_us", "buffer_mode", "max_inflight_sends"},
          "TX queue")) {
    return false;
  }
  try {
    daqiri::EngineType _engine_type = engine_type;

    if (engine_type == daqiri::EngineType::DEFAULT) {
      _engine_type = daqiri::EngineFactory::get_default_engine_type();
    }

    if (q_item["poll_mode"].IsDefined()) {
      q.poll_mode_ = daqiri::queue_poll_mode_from_string(q_item["poll_mode"].as<std::string>());
      if (q.poll_mode_ == daqiri::QueuePollMode::INVALID) {
        DAQIRI_LOG_ERROR("Invalid TX poll_mode '{}'; valid values are indirect and direct",
                         q_item["poll_mode"].as<std::string>());
        return false;
      }
    }

    if (q.poll_mode_ == daqiri::QueuePollMode::DIRECT) {
      if (_engine_type != daqiri::EngineType::IBVERBS && _engine_type != daqiri::EngineType::RDMA) {
        DAQIRI_LOG_WARN(
            "TX poll_mode direct is supported only by the raw ibverbs and RDMA engines; "
            "configured engine is {}",
            daqiri::engine_type_to_string(_engine_type));
        return false;
      }
      bool forbidden_field = false;
      for (const char* field : {"cpu_core", "batch_size"}) {
        if (q_item[field].IsDefined()) {
          DAQIRI_LOG_WARN("TX queue '{}' must omit {} when poll_mode is direct",
                          q_item["name"].as<std::string>(), field);
          forbidden_field = true;
        }
      }
      if (forbidden_field) {
        return false;
      }
    }

    if (!parse_tx_queue_common_config(q_item, q, parse_memory_regions,
                                      q.poll_mode_ == daqiri::QueuePollMode::INDIRECT)) {
      return false;
    }

  } catch (const std::exception& e) {
    DAQIRI_LOG_ERROR("Error parsing TxQueueConfig: {}", e.what());
    return false;
  }
  return true;
}
