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

#include <iostream>
#include <string>

#include <daqiri/common.h>
#include "src/engine.h"

namespace {

bool validate_drop_flows() {
  using namespace daqiri;
  auto parse = [](const std::string& action, FlowConfig& flow) {
    return YAML::convert<NetworkConfig>::parse_flow_config(
        YAML::Load("name: discard\nid: 1\nmatch: {flex_item_id: 2, val: 3, mask: 255}\n" + action),
        flow);
  };
  NetworkConfig config{};
  config.common_.stream_type = StreamType::RAW;
  auto& intf = config.ifs_.emplace_back();
  intf.rx_.flex_items_.push_back({"sample", 2, 4096, 0});
  auto& flow = intf.rx_.flows_.emplace_back();

  for (const auto engine : {EngineType::DPDK, EngineType::IBVERBS}) {
    config.common_.engine_type = engine;
    for (const auto* action : {"action: {type: drop}", "actions: [{type: drop}]"}) {
      if (!parse(action, flow) || flow.action_.type_ != FlowType::DROP ||
          flow_type_to_string(flow.action_.type_) != "drop" || !validate_network_config(config)) {
        return false;
      }
    }
  }
  for (const auto* action : {"actions: [{type: drop}, {type: queue, id: 0}]",
                             "actions: [{type: vlan_pop}, {type: drop}]"}) {
    if (!parse(action, flow) || validate_network_config(config)) {
      return false;
    }
  }
  if (parse("action: {type: drop, id: 0}", flow) || parse("action: {type: drop, ids: [0]}", flow) ||
      !parse("action: {type: drop}", flow)) {
    return false;
  }

  intf.tx_.flows_ = {flow};
  if (validate_network_config(config)) {
    return false;
  }
  intf.tx_.flows_.clear();
  config.common_.loopback_ = LoopbackType::LOOPBACK_TYPE_SW;
  if (validate_network_config(config)) {
    return false;
  }
  config.common_.loopback_ = LoopbackType::DISABLED;
  config.common_.stream_type = StreamType::SOCKET;
  config.common_.engine_type = EngineType::SOCKET;
  if (validate_network_config(config)) {
    return false;
  }
  config.common_.stream_type = StreamType::RAW;
  config.common_.engine_type = EngineType::IBVERBS;
  flow.match_.flex_item_match_.flex_item_id_ = 99;
  return !validate_network_config(config);
}

}  // namespace

int main() {
  if (!validate_drop_flows()) {
    std::cerr << "RX drop flow validation failed\n";
    return 1;
  }
  const std::string config = R"yaml(%YAML 1.2
---
daqiri:
  cfg:
    version: 1
    stream_type: socket
    master_core: 0
    memory_regions:
      - name: DATA
        kind: host
        affinity: 0
        num_bufs: 1
        buf_size: 2048
    interfaces:
      - name: udp
        address: 127.0.0.1
        socket_config:
          mode: client
          remote_addr: udp://127.0.0.1:9
          max_payload_size: 2048
        rx:
          queues:
            - name: RX
              id: 0
              cpu_core: -1
              batch_size: 1
              memory_regions:
                - MISSING
)yaml";

  const daqiri::Status status = daqiri::daqiri_init_from_yaml_string(config);
  if (status == daqiri::Status::SUCCESS) {
    daqiri::shutdown();
    return 1;
  }
  if (status != daqiri::Status::INTERNAL_ERROR) {
    return 1;
  }

  const std::string pcie_config = R"yaml(daqiri:
  cfg:
    version: 1
    stream_type: pcie
    loopback: sw
    master_core: 0
    memory_regions:
      - name: GPU
        kind: device
        owned: true
        affinity: 0
        num_bufs: 1
        buf_size: 4096
    interfaces:
      - name: pcie0
        address: loopback
        rx:
          queues:
            - name: rx0
              id: 0
              cpu_core: 0
              batch_size: 1
              memory_regions: [GPU]
)yaml";
  daqiri::NetworkConfig parsed;
  if (daqiri::parse_network_config_from_yaml_string(pcie_config, parsed) !=
      daqiri::Status::SUCCESS) {
    return 1;
  }
  // Rejection must precede engine resolution and external pointer validation.
  parsed.common_.engine_type = daqiri::EngineType::UNKNOWN;
  alignas(256) char buffer[4096]{};
  const daqiri::MemoryRegionBindings bindings{{"GPU", {buffer, sizeof(buffer)}}};
  const auto bound_status = daqiri::daqiri_init(parsed, bindings);
  if (bound_status == daqiri::Status::SUCCESS) {
    daqiri::shutdown();
  }
  return bound_status == daqiri::Status::INVALID_PARAMETER &&
                 parsed.common_.engine_type == daqiri::EngineType::UNKNOWN
             ? 0
             : 1;
}
