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

namespace {

constexpr char kInvalidSocketConfig[] = R"yaml(%YAML 1.2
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

#if DAQIRI_ENGINE_IBVERBS
constexpr char kRawIbverbsConfig[] = R"yaml(%YAML 1.2
---
daqiri:
  cfg:
    version: 1
    stream_type: raw
    engine: ibverbs
    master_core: 0
    memory_regions:
      - name: DATA
        kind: host
        affinity: 0
        num_bufs: 64
        buf_size: 2048
    interfaces:
      - name: raw
        address: test_port
)yaml";

constexpr char kVlanPopConfig[] = R"yaml(
        rx:
          queues:
            - name: RX
              id: 0
              cpu_core: -1
              batch_size: 1
              memory_regions: [DATA]
          flows:
            - name: pop
              id: 1
              match: {udp_dst: 5000}
              actions:
                - {type: vlan_pop}
                - {type: queue, id: 0}
)yaml";

constexpr char kVlanPushConfig[] = R"yaml(
        tx:
          queues:
            - name: TX
              id: 0
              cpu_core: -1
              batch_size: 1
              memory_regions: [DATA]
          flows:
            - name: push
              id: 1
              actions:
                - {type: vlan_push, vlan_id: 42}
)yaml";
#endif

bool expect_init_status(const char* description, const std::string& config,
                        daqiri::Status expected) {
  const daqiri::Status status = daqiri::daqiri_init_from_yaml_string(config);
  if (status == daqiri::Status::SUCCESS) {
    daqiri::shutdown();
  }
  if (status != expected) {
    std::cerr << description << " returned status " << static_cast<int>(status) << ", expected "
              << static_cast<int>(expected) << '\n';
    return false;
  }
  return true;
}

}  // namespace

int main() {
  using daqiri::Status;
  if (!expect_init_status("Invalid socket memory region", kInvalidSocketConfig,
                          Status::INTERNAL_ERROR)) {
    return 1;
  }
#if DAQIRI_ENGINE_IBVERBS
  const std::string rx_config = std::string(kRawIbverbsConfig) + kVlanPopConfig;
  const std::string tx_config = std::string(kRawIbverbsConfig) + kVlanPushConfig;
  if (!expect_init_status("Raw ibverbs RX VLAN pop", rx_config, Status::NOT_SUPPORTED) ||
      !expect_init_status("Raw ibverbs TX VLAN push", tx_config, Status::NOT_SUPPORTED) ||
      !expect_init_status("Invalid socket memory region after VLAN rejection", kInvalidSocketConfig,
                          Status::INTERNAL_ERROR) ||
      !expect_init_status("Raw ibverbs RX VLAN pop retry", rx_config, Status::NOT_SUPPORTED)) {
    return 1;
  }
#endif
  return 0;
}
