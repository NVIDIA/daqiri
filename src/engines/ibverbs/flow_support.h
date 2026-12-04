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

#pragma once

#include <daqiri/logging.hpp>
#include <daqiri/types.h>

namespace daqiri::detail {

inline Status validate_ibverbs_flow_actions(const std::vector<FlowAction>& actions,
                                           const std::string& name, const char* direction) {
  for (const auto& action : actions) {
    if (action.type_ == FlowType::VLAN_PUSH || action.type_ == FlowType::VLAN_POP) {
      DAQIRI_LOG_ERROR("{} flow '{}' uses '{}', which raw ibverbs does not support", direction,
                       name, flow_type_to_string(action.type_));
      return Status::NOT_SUPPORTED;
    }
  }
  return Status::SUCCESS;
}

inline Status validate_ibverbs_flow_config(const NetworkConfig& cfg) {
  for (const auto& intf : cfg.ifs_) {
    for (const auto& flow : intf.rx_.flows_) {
      const Status status =
          validate_ibverbs_flow_actions(flow_config_actions(flow), flow.name_, "RX");
      if (status != Status::SUCCESS) {
        return status;
      }
    }
    for (const auto& flow : intf.tx_.flows_) {
      const Status status =
          validate_ibverbs_flow_actions(flow_config_actions(flow), flow.name_, "TX");
      if (status != Status::SUCCESS) {
        return status;
      }
    }
  }

  return Status::SUCCESS;
}

}  // namespace daqiri::detail
